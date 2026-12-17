// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * MidiOutlet.h — MIDI outlets: some of the MIDI channels a clock group's
 * engines send their host, sent out of another place in the host as well.
 *
 * A host gives each plugin one MIDI output, and some give it no choice of
 * channel: what a plugin sends on sixteen channels reaches another track as
 * one stream. An outlet is a second plugin's way round that. It has no
 * engine. It is a member of the engines' clock group (ClockMember.h), set to
 * some channels, and its render gives its own host what the engines' clients
 * sent on those channels, each message on the frame the engine gives it. The
 * engine's own MIDI output is as it is with no outlet.
 *
 * A SENDER is an engine of a clock group. What its clients send it is read
 * as it goes in (client_send_tap.h, `sent` below), and a channel message for
 * its host's MIDI port, or for every port, is copied to the outlets of its
 * group: one that "/clockwork/schedule" holds to a time, as the client
 * schedules it, which is before that time, and one sent as it stands. The
 * outlet holds the copy to its time. So an outlet rendered before the engine
 * in a cycle, or after, has the message on the same frame. A flush of what
 * the engine holds for its clients ("/clockwork/sched/flush", of the
 * "default" tag) discards the copies that have not yet come out. A host that
 * embeds an engine hands the outlets nothing itself.
 *
 * A copy's time is the send's own trailing timetag if it has one, else its
 * schedule's, else now: the first frame of the outlet's next render. One
 * difference from the engine: it refuses a send whose own timetag is for
 * later than the block it meets it in, and an outlet holds its copy to that
 * time.
 *
 * An outlet is IDLE while its host does not render it. A sender's clock counts
 * the frames its own host renders, so a host that stops rendering the outlet
 * alone does not stop the senders, and what they went on sending would pile up
 * in it. So an idle outlet is sent nothing, and what it misses is counted. It
 * is idle from when its host says so (`idle`), or from when its group's clock
 * is kIdleAfter past its last render, as a host need not say so; and until its
 * next render. That one ends the notes the outlet left sounding, since their
 * note offs may be among what it missed, and lets go of what it still holds
 * that is due, as clockwork_ingress_mark_stale does for an engine: what is for
 * later comes out at its time.
 *
 * An outlet holds kHeld messages. One sent while it holds that many is lost,
 * and counted. A note does not sound on because its note off was lost, or was
 * missed while the outlet was idle: the outlet ends the note itself, once it
 * has rendered the time the note off was for.
 *
 * A WATCHED outlet is also told of every channel message the senders of its
 * group hand over, on any channel, and gives them as their times come
 * (clockwork_midi_outlet_seen): for a window that shows what is being sent.
 *
 * THREADS. An outlet's render is its host's audio thread's alone: it takes
 * no lock and allocates nothing, and nor does `idle`, which is any thread's.
 * Everything else is any thread but the audio thread, and takes the table's
 * lock for a few instructions. A client's send takes
 * it only for a message that may be a MIDI send or a flush, and only while
 * the process has an outlet.
 *
 * The outlets and senders of a process are kept in this binary. Two binaries
 * of one plugin in a process (its formats) each have their own, and do not
 * yet hand over to each other.
 */
#pragma once

#include "clockwork_embed.h"

#include "client_send_tap.h"
#include "clock/timetag.h"
#include "embed/ClockGroup.h"
#include "clockwork_prefix.h"
#include "host/osc_reader.h"
#include "midi_wire.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

namespace clockwork::midi_outlet {

// The most senders in a process, and for an outlet: the most messages on
// their way from the senders to its render, the most its render holds for
// their times, and the most it keeps for clockwork_midi_outlet_seen.
constexpr uint32_t kSenders = 64;
constexpr uint32_t kHeld    = 1024;
constexpr size_t   kSeen    = 2048;

// How far the group's clock goes past an outlet's last render, in seconds,
// before the outlet is idle without its host having said so. It is more than
// a host renders some of its plugins ahead of others by.
constexpr double kIdleAfter = 1.0;

// A channel message on its way out, with the time it is for and who sent it.
struct Held {
    double   time;       // NTP seconds; 0: now, the first frame of the next render
    uint64_t stops;      // the sender's count of stops as it was sent (Table::stops)
    uint8_t  sender;
    uint8_t  bytes[3];
    uint8_t  length;
};

} // namespace clockwork::midi_outlet

struct ClockworkMidiOutlet {
    using Held = clockwork::midi_outlet::Held;

    uint64_t group = 0;
    double   origin = 0.0;
    double   rate = 0.0;
    ClockworkClockMember* member = nullptr;
    std::atomic<uint16_t> channels { 0 };   // bit 0 is channel 1

    // From the senders to the render: written under the table's lock, one
    // writer at a time, and read by the render alone. `written` counts what
    // has gone in, and `left` what has come out or been let go of since: the
    // outlet holds the difference, in the ring and the store.
    std::array<Held, clockwork::midi_outlet::kHeld> ring {};
    std::atomic<uint32_t> written { 0 }, left { 0 };

    // The render's alone: how far it has read the ring, and what it has taken
    // from it, in time order.
    uint32_t read = 0;
    std::array<Held, clockwork::midi_outlet::kHeld> store {};
    uint32_t stored = 0;

    // Sets of notes, a bit each, 128 to a channel. The render's: the ones it
    // has sent on and not off, and of those the ones it is to end itself. The
    // senders': the ones whose note offs did not reach it, and the time of the
    // latest of those note offs (0: none).
    std::array<uint64_t, 32> sounding {}, ending {};
    std::array<std::atomic<uint64_t>, 32> unended {};
    std::atomic<double> unendedAt { 0.0 };

    std::atomic<uint64_t> late { 0 }, dropped { 0 }, missed { 0 };

    // Its group's clock, and the time on it that its last render ended, or
    // that it joined. 0: its host has said since that it is idle.
    std::shared_ptr<clockwork::ClockGroup> clock;
    std::atomic<double> ran { 0.0 };

    // For a window (clockwork_midi_outlet_watch). `reached`: the time its
    // renders have got to, which is the time a message must be before to
    // have come out in them (0: none yet). `seen`, under the table's lock:
    // what it has been told of and clockwork_midi_outlet_seen has not given.
    std::atomic<bool> watched { false };
    std::atomic<double> reached { 0.0 };
    std::vector<Held> seen;

    bool join(ClockworkStatus* status) {
        member = clockwork_clock_member_join(group, rate, origin, status);
        if (!member) return false;
        clock = clockwork::ClockGroup::of(group);   // open already: the member holds it
        ran.store(clockwork_clock_member_time(member, 0), std::memory_order_relaxed);
        return true;
    }

    // Whether it is idle when its group's clock is at `now`.
    bool idleAt(double now) const {
        const double last = ran.load(std::memory_order_relaxed);
        return last == 0.0 || now - last > clockwork::midi_outlet::kIdleAfter;
    }

    // The notes a channel message ends, as `end(index, bits)` of a set.
    template <typename End>
    static void ends(const uint8_t* bytes, End end) {
        const size_t  channel = (bytes[0] & 0x0Fu) * 2u;
        const uint8_t kind    = bytes[0] & 0xF0u;
        if (kind == 0x80 || (kind == 0x90 && bytes[2] == 0)) {
            end(channel + bytes[1] / 64u, uint64_t { 1 } << (bytes[1] % 64u));
        } else if (kind == 0xB0 && (bytes[1] == 120 || bytes[1] >= 123)) {
            // All Sound Off, and All Notes Off with the mode messages that are one too
            end(channel, ~uint64_t { 0 });
            end(channel + 1, ~uint64_t { 0 });
        }
    }

    // The render's: keep `sounding` with a channel message as it is sent.
    void sounds(const uint8_t* bytes) {
        if ((bytes[0] & 0xF0u) == 0x90 && bytes[2] != 0)
            sounding[(bytes[0] & 0x0Fu) * 2u + bytes[1] / 64u] |= uint64_t { 1 } << (bytes[1] % 64u);
        else
            ends(bytes, [this](size_t i, uint64_t notes) { sounding[i] &= ~notes; });
    }

    // Under the table's lock. False: it holds all it can.
    bool push(const Held& held) {
        const uint32_t at = written.load(std::memory_order_relaxed);
        if (at - left.load(std::memory_order_acquire) == clockwork::midi_outlet::kHeld) return false;
        ring[at % clockwork::midi_outlet::kHeld] = held;
        written.store(at + 1, std::memory_order_release);
        return true;
    }

    // Under the table's lock: a message does not reach it, the group's clock
    // being at `now`. The notes it would have ended are the render's to end.
    void lose(const Held& held, double now) {
        ends(held.bytes, [&](size_t i, uint64_t notes) {
            unended[i].fetch_or(notes, std::memory_order_relaxed);
            const double at = held.time == 0.0 ? now : held.time;
            if (at > unendedAt.load(std::memory_order_relaxed)) unendedAt.store(at, std::memory_order_release);
        });
    }
};

namespace clockwork::midi_outlet {

// An engine whose clients' MIDI sends are copied: under the table's lock.
struct Sender {
    bool        taken = false;
    uint64_t    group = 0;
    const void* base  = nullptr;   // its arena, which names it and is never read
    std::array<char, CLOCKWORK_MIDI_WIRE_PORT_MAX + 1> port {};   // its host's MIDI output; "": none
};

// The outlets and the senders of this binary.
struct Table {
    std::mutex lock;   // never the audio thread's
    std::vector<ClockworkMidiOutlet*> outlets;
    std::atomic<uint32_t> listening { 0 };   // how many outlets there are
    std::array<Sender, kSenders> senders {};
    // How many times each sender has stopped or gone. A render reads its
    // sender's count to tell a message handed over before a stop, which is
    // discarded, from one handed over since.
    std::array<std::atomic<uint64_t>, kSenders> stops {};
    // The copies of each sender's messages that were lost because an outlet
    // held all it could.
    std::array<std::atomic<uint64_t>, kSenders> dropped {};
    // The ones an outlet missed because it was idle, and how many outlets of
    // its group, of those with channels, were idle at its last channel message.
    std::array<std::atomic<uint64_t>, kSenders> missed {};
    std::array<std::atomic<uint32_t>, kSenders> idle {};
};

inline Table& table() {
    static Table t;
    return t;
}

inline bool current(const Table& t, const Held& held) {
    return held.sender < kSenders && t.stops[held.sender].load(std::memory_order_acquire) == held.stops;
}

void sent(const void* base, const uint8_t* osc, uint32_t bytes);

inline ClockworkMidiOutlet* join(uint64_t group, double rate, double origin, ClockworkStatus* status) {
    auto* outlet = new (std::nothrow) ClockworkMidiOutlet();
    if (!outlet) {
        if (status) *status = CLOCKWORK_E_NOMEM;
        return nullptr;
    }
    outlet->group  = group;
    outlet->origin = origin;
    outlet->rate   = rate;
    if (!outlet->join(status)) {
        delete outlet;
        return nullptr;
    }
    Table& t = table();
    const std::lock_guard<std::mutex> lock(t.lock);
    t.outlets.push_back(outlet);
    t.listening.store(static_cast<uint32_t>(t.outlets.size()), std::memory_order_release);
    return outlet;
}

inline void leave(ClockworkMidiOutlet* outlet) {
    if (!outlet) return;
    {
        Table& t = table();
        const std::lock_guard<std::mutex> lock(t.lock);
        t.outlets.erase(std::remove(t.outlets.begin(), t.outlets.end(), outlet), t.outlets.end());
        t.listening.store(static_cast<uint32_t>(t.outlets.size()), std::memory_order_release);
    }
    clockwork_clock_member_leave(outlet->member);
    delete outlet;
}

// A member counts at one rate: it leaves, and joins again at the new one.
inline ClockworkStatus rate(ClockworkMidiOutlet* outlet, double rate) {
    if (!outlet) return CLOCKWORK_E_ARG;
    if (rate == outlet->rate) return CLOCKWORK_OK;
    ClockworkStatus status = CLOCKWORK_OK;
    ClockworkClockMember* member = clockwork_clock_member_join(outlet->group, rate, outlet->origin, &status);
    if (!member) return status;
    clockwork_clock_member_leave(outlet->member);
    outlet->member = member;
    outlet->rate   = rate;
    return CLOCKWORK_OK;
}

inline uint32_t render(ClockworkMidiOutlet* outlet, double stamp, uint32_t frames, ClockworkEmbedMidi* events, uint32_t capacity) {
    if (!outlet || !outlet->member || frames == 0) return 0;
    Table& t = table();
    // The time of this render's first frame, on the clock the engines keep.
    // 0: the outlet is finding its place on that clock, and what it has been
    // sent waits for the next render.
    const double first = clockwork_clock_member_render(outlet->member, stamp, frames);
    if (first == 0.0) return 0;
    // The frame of this render nearest to a message's time, as the engine finds
    // the frame of one for its host's own port (clockwork_host_midi_out_route).
    // Below 0 its time has passed. One for now is for the first frame.
    const auto frameOf = [first, rate = outlet->rate](const Held& held) {
        return held.time == 0.0 ? 0.0 : std::floor((held.time - first) * rate + 0.5);
    };

    // Whether a message is to be let go of: its sender has stopped since, or
    // the outlet has been idle and it is due.
    const bool woken = outlet->idleAt(first);
    const auto gone = [&](const Held& held) {
        if (!current(t, held)) return true;
        if (!woken || (held.time != 0.0 && frameOf(held) >= 0.0)) return false;
        outlet->missed.fetch_add(1, std::memory_order_relaxed);
        t.missed[held.sender].fetch_add(1, std::memory_order_relaxed);
        return true;
    };
    if (woken) {
        outlet->ending = outlet->sounding;
        const auto store = outlet->store.begin();
        outlet->stored = static_cast<uint32_t>(std::remove_if(store, store + outlet->stored, gone) - store);
    }

    // What the senders have handed over since the last render, each put in
    // its place by its time: after the ones for the same time, so that what
    // was sent first comes out first.
    const uint32_t written = outlet->written.load(std::memory_order_acquire);
    for (; outlet->read != written; ++outlet->read) {
        const Held& held = outlet->ring[outlet->read % kHeld];
        if (gone(held)) continue;
        uint32_t place = outlet->stored;
        while (place > 0 && outlet->store[place - 1].time > held.time) --place;
        std::memmove(&outlet->store[place + 1], &outlet->store[place], sizeof(Held) * (outlet->stored - place));
        outlet->store[place] = held;
        ++outlet->stored;
    }

    outlet->ran.store(first + static_cast<double>(frames) / outlet->rate, std::memory_order_relaxed);
    // A message comes out in this render when its nearest frame is one of
    // the render's (below).
    const double reached = first + (static_cast<double>(frames) - 0.5) / outlet->rate;
    outlet->reached.store(reached, std::memory_order_relaxed);

    uint32_t taken = 0, out = 0;
    // The notes it is to end itself end before anything else comes out, over
    // as many renders as that takes.
    for (size_t i = 0; i < outlet->ending.size(); ++i)
        for (uint64_t& notes = outlet->ending[i]; notes != 0 && out < capacity; notes &= notes - 1) {
            const size_t note = (i % 2) * 64 + static_cast<size_t>(std::countr_zero(notes));
            ClockworkEmbedMidi& e = events[out++];
            e = { 0, { static_cast<uint8_t>(0x80 | (i / 2)), static_cast<uint8_t>(note), 0 }, 3 };
            outlet->sounds(e.bytes);
        }
    for (; taken < outlet->stored && out < capacity; ++taken) {
        const Held& held = outlet->store[taken];
        if (!current(t, held)) continue;
        // A time a hair before the next render's first frame is that frame,
        // and waits for it.
        const double frame = frameOf(held);
        if (frame >= static_cast<double>(frames)) break;
        if (frame < 0.0) outlet->late.fetch_add(1, std::memory_order_relaxed);
        ClockworkEmbedMidi& e = events[out++];
        e.frame = frame < 0.0 ? 0u : static_cast<uint32_t>(frame);
        std::memcpy(e.bytes, held.bytes, sizeof e.bytes);
        e.length = held.length;
        outlet->sounds(held.bytes);
    }
    outlet->stored -= taken;
    std::memmove(&outlet->store[0], &outlet->store[taken], sizeof(Held) * outlet->stored);
    outlet->left.store(outlet->read - outlet->stored, std::memory_order_release);

    // With all that was due out, and the time of the note offs that did not
    // reach it past, the notes they were for that still sound are its to end,
    // from the next render.
    double at = outlet->unendedAt.load(std::memory_order_acquire);
    if (out < capacity && at != 0.0 && at < reached && outlet->unendedAt.compare_exchange_strong(at, 0.0))
        for (size_t i = 0; i < outlet->ending.size(); ++i)
            outlet->ending[i] |= outlet->unended[i].exchange(0, std::memory_order_relaxed) & outlet->sounding[i];
    return out;
}

// The host has stopped rendering it, until it next does. Any thread.
inline void idle(ClockworkMidiOutlet* outlet) {
    if (outlet) outlet->ran.store(0.0, std::memory_order_relaxed);
}

inline void watch(ClockworkMidiOutlet* outlet, bool watched) {
    if (!outlet) return;
    Table& t = table();
    const std::lock_guard<std::mutex> lock(t.lock);
    outlet->watched.store(watched, std::memory_order_relaxed);
    if (watched) outlet->seen.reserve(kSeen);
    else outlet->seen.clear();
}

inline uint32_t seen(ClockworkMidiOutlet* outlet, ClockworkEmbedMidi* seen, uint32_t capacity) {
    if (!outlet || (!seen && capacity)) return 0;
    Table& t = table();
    const std::lock_guard<std::mutex> lock(t.lock);
    const double reached = outlet->reached.load(std::memory_order_relaxed);
    // What a Stop has discarded is forgotten. Of the rest, the ones whose
    // time has come are given, in time order.
    std::vector<Held> due, rest;
    for (const Held& held : outlet->seen) {
        if (!current(t, held)) continue;
        (held.time < reached ? due : rest).push_back(held);
    }
    std::stable_sort(due.begin(), due.end(), [](const Held& a, const Held& b) { return a.time < b.time; });
    const size_t given = std::min<size_t>(due.size(), capacity);
    for (size_t i = 0; i < given; ++i) {
        seen[i].frame = 0;
        std::memcpy(seen[i].bytes, due[i].bytes, sizeof seen[i].bytes);
        seen[i].length = due[i].length;
    }
    rest.insert(rest.end(), due.begin() + static_cast<std::ptrdiff_t>(given), due.end());
    outlet->seen.swap(rest);
    return static_cast<uint32_t>(given);
}

// An engine of `group`, whose arena is `base`, becomes a sender: its place
// among the table's, or -1 for no group or when the process has its 64.
inline int senderJoin(uint64_t group, const void* base) {
    if (group == 0u || !base) return -1;
    Table& t = table();
    const std::lock_guard<std::mutex> lock(t.lock);
    for (uint32_t i = 0; i < kSenders; ++i)
        if (!t.senders[i].taken) {
            t.senders[i] = Sender { true, group, base, {} };
            t.dropped[i].store(0, std::memory_order_relaxed);
            t.missed[i].store(0, std::memory_order_relaxed);
            t.idle[i].store(0, std::memory_order_relaxed);
            // From the first there is, a client's send is read (`sent`).
            clientSendTap().store(&sent, std::memory_order_release);
            return static_cast<int>(i);
        }
    return -1;
}

// What the sender's clients have sent that has not yet come out is discarded.
inline void senderStopped(int place) {
    if (place >= 0) table().stops[static_cast<uint32_t>(place)].fetch_add(1, std::memory_order_release);
}

inline void senderLeave(int place) {
    if (place < 0) return;
    senderStopped(place);
    Table& t = table();
    const std::lock_guard<std::mutex> lock(t.lock);
    t.senders[static_cast<uint32_t>(place)] = Sender {};
}

// The MIDI output port the sender's host has, by the name its clients send
// to. NULL or "": none, and nothing is copied.
inline void senderPort(int place, const char* name) {
    if (place < 0) return;
    Table& t = table();
    const std::lock_guard<std::mutex> lock(t.lock);
    auto& port = t.senders[static_cast<uint32_t>(place)].port;
    port.fill('\0');
    if (name) std::strncpy(port.data(), name, port.size() - 1);
}

inline uint64_t senderDropped(int place) {
    return place < 0 ? 0u : table().dropped[static_cast<uint32_t>(place)].load(std::memory_order_relaxed);
}

inline uint64_t senderMissed(int place) {
    return place < 0 ? 0u : table().missed[static_cast<uint32_t>(place)].load(std::memory_order_relaxed);
}

inline uint32_t senderIdle(int place) {
    return place < 0 ? 0u : table().idle[static_cast<uint32_t>(place)].load(std::memory_order_relaxed);
}

// The time a group's clock has got to: the end of its latest cycle. 0: no
// clock is running.
inline double timeOf(const ClockGroup& clock) {
    ClockGroup::Block latest;
    return clock.latest(latest) ? latest.epoch + static_cast<double>(latest.position + latest.frames) / latest.rate : 0.0;
}

// Under the table's lock: a channel message of the sender at `place`, for
// `time` (0: now), to the outlets of its group that send its channel, and to
// the ones that are watched.
inline void hand(Table& t, uint32_t place, double time, const uint8_t* bytes, uint32_t length) {
    const uint16_t channel = static_cast<uint16_t>(1u << (bytes[0] & 0x0F));
    Held held {};
    held.time   = time;
    held.stops  = t.stops[place].load(std::memory_order_acquire);
    held.sender = static_cast<uint8_t>(place);
    std::memcpy(held.bytes, bytes, length);
    held.length = static_cast<uint8_t>(length);
    uint32_t idle = 0;
    for (ClockworkMidiOutlet* outlet : t.outlets) {
        if (outlet->group != t.senders[place].group) continue;
        const uint16_t channels = outlet->channels.load(std::memory_order_relaxed);
        const double now = timeOf(*outlet->clock);
        if (outlet->idleAt(now)) {
            if (channels) ++idle;
            if (channels & channel) {
                outlet->missed.fetch_add(1, std::memory_order_relaxed);
                t.missed[place].fetch_add(1, std::memory_order_relaxed);
                outlet->lose(held, now);
            }
            continue;
        }
        if ((channels & channel) && !outlet->push(held)) {
            outlet->dropped.fetch_add(1, std::memory_order_relaxed);
            t.dropped[place].fetch_add(1, std::memory_order_relaxed);
            outlet->lose(held, now);
        }
        if (outlet->watched.load(std::memory_order_relaxed)) {
            if (outlet->seen.size() == kSeen) outlet->seen.erase(outlet->seen.begin());
            outlet->seen.push_back(held);
        }
    }
    t.idle[place].store(idle, std::memory_order_relaxed);
}

// The sender whose arena is `base`, under the table's lock: its place, or -1.
inline int senderOf(const Table& t, const void* base) {
    for (uint32_t i = 0; i < kSenders; ++i)
        if (t.senders[i].taken && t.senders[i].base == base) return static_cast<int>(i);
    return -1;
}

// A message a client has sent the engine whose arena is `base`
// (client_send_tap.h). Any thread but the audio thread's.
inline void sent(const void* base, const uint8_t* osc, uint32_t bytes) {
    Table& t = table();
    if (!osc || t.listening.load(std::memory_order_acquire) == 0) return;
    // Whether the message opens with `address`: all of one, with its NUL, or
    // the start of one.
    const auto opens = [osc, bytes](const char* address, size_t length) {
        return bytes >= length && std::memcmp(osc, address, length) == 0;
    };

    if (opens(CLOCKWORK_SYS("sched/flush"), sizeof(CLOCKWORK_SYS("sched/flush")))) {
        // Of the tag a scheduled send is held under: "default", which a flush
        // with no tag, or "", is of as well (clockwork_sched_flush_route).
        clockwork_host::OscReader r(osc, bytes);
        const char* tag = nullptr;
        if (!r.ok() || (r.peekType() != 0 && !r.readString(tag))) return;
        if (tag && *tag && std::strcmp(tag, "default") != 0) return;
        const std::lock_guard<std::mutex> lock(t.lock);
        senderStopped(senderOf(t, base));
        return;
    }

    if (!opens(CLOCKWORK_SYS("schedule"), sizeof(CLOCKWORK_SYS("schedule"))) && !opens(CLOCKWORK_SYS("midi/out/"), CLOCKWORK_SYS_LEN("midi/out/")))
        return;
    ClockworkMidiWireOut send {};
    // a channel message: not a system one, which has no channel to be an outlet's
    if (!clockwork_midi_wire_out_timed(osc, bytes, &send) || send.len < 2 || send.bytes[0] < 0x80 || send.bytes[0] >= 0xF0) return;
    const double time = send.when != 0 ? clockwork::Timetag::fromNtp(send.when).ntpSeconds() : 0.0;
    if (!(time >= 0.0 && time < 1.0e10)) return;

    const std::lock_guard<std::mutex> lock(t.lock);
    const int place = senderOf(t, base);
    if (place < 0) return;
    // For its host's port, or for every port: what the engine gives its host
    // (clockwork_host_midi_out_route).
    const Sender& sender = t.senders[static_cast<uint32_t>(place)];
    if (sender.port[0] == '\0' || (std::strcmp(send.port, "*") != 0 && std::strcmp(send.port, sender.port.data()) != 0)) return;
    // Every channel is the message on each of the 16.
    const uint32_t first = send.every_channel ? 0u : send.bytes[0] & 0x0Fu, last = send.every_channel ? 15u : first;
    for (uint32_t c = first; c <= last; ++c) {
        const uint8_t one[3] = { static_cast<uint8_t>((send.bytes[0] & 0xF0) | c), send.bytes[1], send.bytes[2] };
        hand(t, static_cast<uint32_t>(place), time, one, send.len);
    }
}

} // namespace clockwork::midi_outlet
