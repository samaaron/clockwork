// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * ClockGroup.h — what the engines of one clock group keep between them.
 *
 * A DAW loads several instances of a plugin, each an engine with its own
 * clock and timeline. Engines attached with the same clock_group
 * (clockwork_embed.h) share one record. It holds two things, written and
 * read by the audio threads of several engines without a lock:
 *
 *   - the audio cycles the host has lately begun: for each, the host's stamp
 *     as the first engine was called, and where its first frame is in the
 *     group's count of frames. An engine that joins reads them to find which
 *     cycle its own render is in, and so where it is in that count.
 *   - the timeline as the engines keep it: written by an engine when its own
 *     moves, read by an engine that joins.
 *
 * WHERE THE RECORD LIVES. A plugin's formats are separate binaries (an Audio
 * Unit and a VST3 of one plugin), each with a Clockwork of its own, and a DAW
 * loads both into one process. For their engines to keep one clock the record
 * is shared memory with a name made from the process's id and the group's
 * number, which each binary opens for itself. Nothing but numbers is kept in
 * it, and every one is used as a number: whatever another process of the same
 * user wrote there, it could make the engines' time wrong and nothing else.
 * A process's id is used again once it has ended, so the record also says
 * when its process started, and one that says another time is a dead
 * process's: it is removed and made afresh. Where shared memory cannot be had
 * (a sandbox that refuses it, a target with none) the record is this binary's
 * own, and the engines of one binary still share it.
 *
 * Nothing here decides anything about the clock. The rules are
 * clockwork_embed.cpp's (onGroupClock).
 */
#pragma once

#include "clockwork_clock_state.h"   // doubleToBits, bitsToDouble
#include "shm_segment.hpp"           // shm_create, shm_open_existing, shm_close, shm_remove

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

#if defined(__APPLE__)
#  include <TargetConditionals.h>
#  if TARGET_OS_OSX
#    include <libproc.h>
#  endif
#endif

namespace clockwork {

class ClockGroup {
public:
    // The group numbered `number`, opened if this binary has not opened it.
    // It lasts for as long as an engine holds it: a group every engine has
    // left, in every binary, is over, and the next engine with its number
    // starts another. Not the audio thread's: it locks, may allocate, and
    // opens shared memory.
    static std::shared_ptr<ClockGroup> of(uint64_t number) {
        const std::lock_guard<std::mutex> lock(sMutex);
        for (auto it = sGroups.begin(); it != sGroups.end();)
            it = it->second.expired() ? sGroups.erase(it) : std::next(it);
        std::weak_ptr<ClockGroup>& slot = sGroups[number];
        std::shared_ptr<ClockGroup> group = slot.lock();
        if (!group) slot = group = std::make_shared<ClockGroup>(number);
        return group;
    }

    // Whether a group opened from now on is shared with the other binaries in
    // the process. On, but for a test of the record a binary keeps on its own.
    static void shareBetweenBinaries(bool on) { sSharing.store(on, std::memory_order_relaxed); }

    // The name of group `number`'s shared memory in this process. The digit is the record's layout: two binaries
    // built with different layouts (two versions of a plugin, side by side) keep two records, and do not share.
    // Short enough for the 31 characters macOS allows a name.
    static std::string nameOf(uint64_t number) {
        return "cwcg1_" + inBase36(processId()) + "_" + inBase36(number);
    }

    explicit ClockGroup(uint64_t number) {
        if (sSharing.load(std::memory_order_relaxed)) openShared(number);
        if (!mState) {
            mOwn = std::make_unique<State>();
            mState = mOwn.get();
        }
    }
    ~ClockGroup() { leaveShared(); }
    ClockGroup(const ClockGroup&) = delete;
    ClockGroup& operator=(const ClockGroup&) = delete;

    // Whether the record is shared memory, open to the process's other binaries.
    bool shared() const { return mShm.ptr != nullptr; }

    // One of the host's audio cycles, as the first engine to render in it
    // found it. The group's clock is a count of frames from an epoch: the
    // time of frame `position` is epoch + position / rate, the same number in
    // every engine, because each works it out from the same three.
    struct Block {
        uint64_t index = 0;     // which of the group's cycles, counted from 0
        double   stamp = 0.0;   // the host's clock as that engine was called, seconds
        uint64_t position = 0;  // the cycle's first frame, in the group's count
        uint32_t frames = 0;    // its length
        double   epoch = 0.0;   // the time of frame 0 of the count, NTP seconds
        double   rate = 0.0;    // the frames in a second
        double seconds() const { return static_cast<double>(frames) / rate; }
        // The same count as `other`'s: one epoch, one rate.
        bool counts(double otherEpoch, double otherRate) const { return epoch == otherEpoch && rate == otherRate; }
    };

    // The latest cycle begun. False while there is none, and while the first
    // is still being written.
    bool latest(Block& out) const {
        const uint64_t begun = mState->begun.load(std::memory_order_acquire);
        // The newest, or the one before while the newest is being written.
        for (uint64_t back = 1; back <= 2 && back <= begun; ++back)
            if (at(begun - back, out)) return true;
        return false;
    }

    // Begin cycle `block.index`, which must be the one after the latest. True
    // for the engine that began it, false when another already has: several
    // engines render the same cycle, and one of them writes it.
    bool begin(const Block& block) {
        uint64_t expected = block.index;
        if (!mState->begun.compare_exchange_strong(expected, block.index + 1, std::memory_order_acq_rel)) return false;
        // The index is kept one up, so a slot never written reads as no cycle.
        mState->blocks[block.index % kBlocks].write({ static_cast<double>(block.index + 1), block.stamp, static_cast<double>(block.position),
                                                      static_cast<double>(block.frames), block.epoch, block.rate });
        return true;
    }

    // Where the group's clock starts: the latest of the origins of the engines
    // attached before it does, so that no engine's time goes back when it is
    // put on the group's clock. `attached` is for an engine as it attaches,
    // with its own origin.
    void attached(double origin) {
        uint64_t was = mState->start.load(std::memory_order_relaxed);
        while (bitsToDouble(was) < origin
               && !mState->start.compare_exchange_weak(was, doubleToBits(origin), std::memory_order_acq_rel)) {}
    }
    double start() const {
        const double origin = bitsToDouble(mState->start.load(std::memory_order_acquire));
        return aTime(origin) ? origin : 0.0;
    }

    // The timeline as the engines keep it.
    struct Grid {
        double  bpm = 0.0;
        double  origin = 0.0;       // NTP seconds of beat 0
        double  playingAt = 0.0;    // NTP seconds the transport last changed
        bool    playing = false;
        int32_t num = 4, den = 4;
    };
    // False while no engine has given one.
    bool timeline(Grid& out) const {
        std::array<double, 6> v {};
        if (!mState->grid.read(v)) return false;
        // What is read is memory another process of the user's can write: a timeline is taken only if it could
        // be one.
        if (!(v[0] >= 1.0 && v[0] <= kMostBpm) || !aTime(v[1]) || !aTime(v[2]) || !(v[4] >= 1.0 && v[4] <= kMostMeter)
            || !(v[5] >= 1.0 && v[5] <= kMostMeter))
            return false;
        out = { v[0], v[1], v[2], v[3] != 0.0, static_cast<int32_t>(v[4]), static_cast<int32_t>(v[5]) };
        return true;
    }
    void setTimeline(const Grid& grid) {
        mState->grid.write({ grid.bpm, grid.origin, grid.playingAt, grid.playing ? 1.0 : 0.0,
                             static_cast<double>(grid.num), static_cast<double>(grid.den) });
    }

private:
    // N doubles written and read by several audio threads without a lock. A
    // writer makes `count` odd while it writes. A reader that finds it odd, or
    // changed while it read, reads again, kTries times at most: a writer is
    // done in a few instructions unless its thread was taken off the
    // processor, and a reader that gives up does without for this block. A
    // writer that finds another writing does not write: the engines of a group
    // write the same thing.
    template <size_t N> class Shared {
    public:
        bool read(std::array<double, N>& out) const {
            for (int tries = 0; tries < kTries; ++tries) {
                const uint32_t before = mCount.load(std::memory_order_acquire);
                if (before & 1u) continue;
                for (size_t i = 0; i < N; ++i) out[i] = bitsToDouble(mValues[i].load(std::memory_order_relaxed));
                if (mCount.load(std::memory_order_acquire) == before) return true;
            }
            return false;
        }
        void write(const std::array<double, N>& in) {
            uint32_t before = mCount.load(std::memory_order_relaxed);
            if ((before & 1u) || !mCount.compare_exchange_strong(before, before + 1u, std::memory_order_acquire)) return;
            for (size_t i = 0; i < N; ++i) mValues[i].store(doubleToBits(in[i]), std::memory_order_relaxed);
            mCount.store(before + 2u, std::memory_order_release);
        }

    private:
        static constexpr int kTries = 200;
        std::atomic<uint32_t> mCount { 0 };
        std::array<std::atomic<uint64_t>, N> mValues {};
    };

    static constexpr uint64_t kBlocks = 8;
    // The bounds of what is taken from the record. It is memory another
    // process of the user's can write, so a number is used only if it could
    // be what it is kept as: a time within a few centuries of now, a rate and
    // a render no audio has, a count of frames no engine lives to reach.
    static constexpr double kLatestTime = 1.0e10;        // NTP seconds: the year 2216
    static constexpr double kMostRate   = 1.0e6;         // frames a second
    static constexpr double kMostFrames = 1048576.0;     // in one render
    static constexpr double kMostSeconds = 3.2e9;        // of audio counted: a century
    static constexpr double kMostBpm    = 1.0e6;
    static constexpr double kMostMeter  = 1024.0;
    static bool aTime(double t) { return std::isfinite(t) && t >= 0.0 && t < kLatestTime; }
    // "CWC" and the layout of State, which is also the digit in the name (nameOf): another layout is another of both.
    static constexpr uint32_t kMagic = 0x43574301u;

    // The record as it lies in memory. All zero is a group nobody has
    // started, which is what new shared memory is.
    struct State {
        // Shared memory only: that it has been made, the lock engines join
        // and leave under, how many ClockGroups have it open (one a binary),
        // whether the last of them has left and removed its name, and when
        // its process started.
        std::atomic<uint32_t> magic { 0 };
        std::atomic<uint32_t> lock { 0 };
        std::atomic<uint32_t> users { 0 };
        std::atomic<uint32_t> over { 0 };
        std::atomic<uint64_t> startedSeconds { 0 }, startedMicros { 0 };
        // The record proper.
        std::atomic<uint64_t> begun { 0 };           // the cycles begun so far
        std::array<Shared<6>, kBlocks> blocks {};    // the latest of them: index + 1, stamp, position, frames, epoch, rate
        Shared<6> grid {};
        std::atomic<uint64_t> start { 0 };           // a double's bits: the latest origin attached
    };

    bool at(uint64_t index, Block& out) const {
        std::array<double, 6> v {};
        if (!mState->blocks[index % kBlocks].read(v) || v[0] != static_cast<double>(index + 1)) return false;
        // A cycle is taken only if it could be one (the bounds above), and before any of it is made a whole number.
        const bool could = std::isfinite(v[1]) && v[5] >= 1.0 && v[5] <= kMostRate && v[3] >= 1.0 && v[3] <= kMostFrames
                        && v[2] >= 0.0 && v[2] <= v[5] * kMostSeconds && aTime(v[4]) && v[4] > 0.0;
        if (!could) return false;
        out = { index, v[1], static_cast<uint64_t>(v[2]), static_cast<uint32_t>(v[3]), v[4], v[5] };
        return true;
    }

    static uint64_t processId() {
#if defined(_WIN32)
        return static_cast<uint64_t>(GetCurrentProcessId());
#elif defined(__EMSCRIPTEN__)
        return 0;
#else
        return static_cast<uint64_t>(::getpid());
#endif
    }

    static std::string inBase36(uint64_t n) {
        std::string s;
        do {
            s.insert(s.begin(), "0123456789abcdefghijklmnopqrstuvwxyz"[n % 36u]);
            n /= 36u;
        } while (n);
        return s;
    }

    // When this process started, as its system keeps it: what tells this
    // process's record from one a dead process with the same id left behind.
    // False where it cannot be had, and a group is then this binary's own.
    static bool processStarted(uint64_t& seconds, uint64_t& micros) {
#if defined(__APPLE__) && TARGET_OS_OSX
        struct proc_bsdinfo info {};
        if (proc_pidinfo(::getpid(), PROC_PIDTBSDINFO, 0, &info, sizeof info) != static_cast<int>(sizeof info)) return false;
        seconds = info.pbi_start_tvsec;
        micros  = info.pbi_start_tvusec;
        return true;
#elif defined(__linux__)
        // The 22nd field of /proc/self/stat: the ticks from the system's boot to this process's start. The second
        // field is the program's name in brackets, which may itself hold a bracket or a space.
        char text[1024] = {};
        std::FILE* f = std::fopen("/proc/self/stat", "r");
        if (!f) return false;
        const size_t n = std::fread(text, 1, sizeof text - 1, f);
        std::fclose(f);
        text[n] = 0;
        const char* p = std::strrchr(text, ')');
        for (int field = 2; p && field < 22; ++field) p = std::strchr(p + 1, ' ');
        unsigned long long ticks = 0;
        if (!p || std::sscanf(p + 1, "%llu", &ticks) != 1) return false;
        seconds = ticks;
        micros  = 0;
        return true;
#elif defined(_WIN32)
        FILETIME made {}, ended {}, kernel {}, user {};
        if (!GetProcessTimes(GetCurrentProcess(), &made, &ended, &kernel, &user)) return false;
        seconds = (static_cast<uint64_t>(made.dwHighDateTime) << 32u) | made.dwLowDateTime;
        micros  = 0;
        return true;
#else
        (void)seconds;
        (void)micros;
        return false;
#endif
    }

    // False when the lock could not be had in a fifth of a second. Nothing in this process holds it for more than
    // a few instructions, so one held that long was not left by this process's Clockwork.
    static bool take(State* s) {
        for (int tries = 0; tries < 200; ++tries) {
            if (!s->lock.exchange(1u, std::memory_order_acquire)) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }
    static void give(State* s) { s->lock.store(0u, std::memory_order_release); }

    // Open the group's shared memory, making it if this is the first binary
    // to. mState stays null when it cannot be had.
    void openShared(uint64_t number) {
        uint64_t seconds = 0, micros = 0;
        if (!processStarted(seconds, micros)) return;
        mName = nameOf(number);
        for (int attempt = 0; attempt < 4 && !mState; ++attempt) {
            detail_shm_segment::shm_handle h;
            bool made = false;
            try {
                h = detail_shm_segment::shm_create(mName, sizeof(State));
                made = true;
            } catch (const std::runtime_error&) {
                try {
                    h = detail_shm_segment::shm_open_existing(mName);
                } catch (const std::runtime_error&) {
                    continue;   // removed between the two, or shared memory is refused
                }
            }
            auto* s = static_cast<State*>(h.ptr);
            if (made) {
                // New shared memory is zero: a group nobody has started. Its magic is written last.
                s->startedSeconds.store(seconds, std::memory_order_relaxed);
                s->startedMicros.store(micros, std::memory_order_relaxed);
                s->users.store(1u, std::memory_order_relaxed);
                s->magic.store(kMagic, std::memory_order_release);
            } else {
                // Another binary's, if it is this process's and still in use. Its maker may be a moment from
                // writing its magic.
                bool ours = h.size >= sizeof(State);
                for (int waited = 0; ours && waited < 100 && s->magic.load(std::memory_order_acquire) != kMagic; ++waited)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                // Read before its lock is taken: a dead process's record may have been left locked.
                ours = ours && s->magic.load(std::memory_order_acquire) == kMagic
                    && s->startedSeconds.load(std::memory_order_relaxed) == seconds
                    && s->startedMicros.load(std::memory_order_relaxed) == micros;
                bool gone = false;
                if (ours) {
                    if (!take(s)) {
                        // Its lock is held and stays held: not a record to share. This binary keeps its own.
                        detail_shm_segment::shm_close(h);
                        return;
                    }
                    gone = s->over.load(std::memory_order_relaxed) != 0u;
                    if (!gone) s->users.fetch_add(1u, std::memory_order_relaxed);
                    give(s);
                }
                if (!ours || gone) {
                    detail_shm_segment::shm_close(h);
                    // A dead process's, or not a group's at all: removed, to be made afresh. One whose last
                    // user has just left has removed its own name.
                    if (!ours) detail_shm_segment::shm_remove(mName);
                    continue;
                }
            }
            mShm = h;
            mState = s;
        }
    }

    // Leave the shared memory. The last ClockGroup to leave removes its name,
    // and says so in it for a binary that opened it a moment before.
    void leaveShared() {
        if (!mShm.ptr) return;
        auto* s = static_cast<State*>(mShm.ptr);
        if (take(s)) {
            if (s->users.fetch_sub(1u, std::memory_order_relaxed) == 1u) {
                s->over.store(1u, std::memory_order_relaxed);
                detail_shm_segment::shm_remove(mName);
            }
            give(s);
        }
        detail_shm_segment::shm_close(mShm);
        mState = nullptr;
    }

    // The groups this binary has open, by number, and the lock an engine takes to find or make one as it attaches
    // and closes. Never the audio thread's.
    inline static std::mutex sMutex;
    inline static std::map<uint64_t, std::weak_ptr<ClockGroup>> sGroups;
    inline static std::atomic<bool> sSharing { true };   // shareBetweenBinaries

    State* mState = nullptr;
    std::unique_ptr<State> mOwn;            // the record when it is this binary's own
    detail_shm_segment::shm_handle mShm;    // and when it is shared memory
    std::string mName;
};

} // namespace clockwork
