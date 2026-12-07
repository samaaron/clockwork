// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025-2026 Sam Aaron
/*
 * LanesFixture.h — boot clockwork once and drive it a block at a time.
 *
 * The lanes ABI (src/lanes/lanes.h) is the whole of clockwork reduced to five
 * calls: clockwork_init once, then per block clockwork_ingress_write -> clockwork_tick -> read
 * clockwork_audio_out -> clockwork_egress_rt_drain. It needs no audio device, no JUCE
 * device manager and no threads, which makes it the honest surface for
 * testing what clockwork does with bytes and samples.
 *
 * The free functions drive one core, the default lane, booted ONCE for the
 * whole test binary and shared by every test, as a host's engine is; a test
 * that re-booted per case would be testing a lifecycle no host performs. A
 * case that wants cores beside it makes lanes of its own (Lane, below), each
 * a core with its own memory and timeline (docs/ENGINES.md.2).
 *
 * tick() returns the ABSOLUTE frame index of the block it just rendered, which
 * is what lets a test assert exact sample values against a formula rather than
 * against whatever the previous test happened to leave behind.
 */
#pragma once

#include "clockwork_core.h"
#include "clockwork_client.h"
#include "lanes/lanes.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace lanes_test {

// A modest desktop-sized session. Small enough to be quick, large enough that
// wraparound and multi-channel arithmetic are exercised for real.
inline constexpr double   kSampleRate  = 48000.0;
inline constexpr uint32_t kOutChannels = 2;
// Two in as well as two out. Clockwork owns the input staging buffer, so a
// session with no input channels would leave that half of dsp_process
// untested — see the echo case in test_dsp_boundary.cpp.
inline constexpr uint32_t kInChannels  = 2;
inline constexpr uint32_t kBufLength   = 64;

// Reserved lanes, above the device's channels (clockwork_reserve_lanes). Zero
// in the main test binary: reserving widens the engine's channel counts, and
// every case in that binary is written against kInChannels/kOutChannels.
//
// clockwork_lanes_reserved_tests compiles this file with a non-zero value, so
// the lane path — a source port attached above the device's width, pulled into
// the DSP's inputs — is exercised for real in a binary of its own rather than
// perturbing the shared fixture: every case in this binary is written against
// the fixture's one geometry, so a second geometry is a second binary.
#ifndef LANES_FIXTURE_RESERVED_LANES
#define LANES_FIXTURE_RESERVED_LANES 0
#endif
inline constexpr uint32_t kReservedLanes = LANES_FIXTURE_RESERVED_LANES;

// Link Audio's lanes, above the host's (clockwork_reserve_link_audio_lanes).
// Zero in the main binary, for the same reason.
#ifndef LANES_FIXTURE_LINK_AUDIO_LANES
#define LANES_FIXTURE_LINK_AUDIO_LANES 0
#endif
inline constexpr uint32_t kLinkAudioLanes = LANES_FIXTURE_LINK_AUDIO_LANES;

// ── The two regions the fixture supplies as a host ──────────────────────────
//
// The fixture supplies both a config block and a memory region, so all of
// DspConfig is exercised. The values are sentinels chosen to be recognisable
// in a hex dump and impossible to produce by accident: a test asserting on
// them is asserting that clockwork carried these exact bytes, not that it
// produced a plausible number.
inline constexpr uint32_t kGuestConfigSlots[4] = {
    0xC0FFEE01u, 0xC0FFEE02u, 0xC0FFEE03u, 0xC0FFEE04u
};

// Multi-megabyte, on purpose. This is the bulk channel — the region a client
// writes a sample into and a guest writes a rendered blob into — so a fixture
// that could only hold a few kilobytes would test the plumbing at a size where
// the plumbing is not the point. 4 MB is bulk-sized and small enough that
// dsp_new can still scan the whole thing to prove it arrived zeroed.
//
// It is also comfortably larger than the egress ring (clockwork::kDefaultLayout.profile.rt_out_ring_bytes, 128 KB),
// which lets a test ask for a payload the ring cannot carry and watch it be
// refused there while the region carries it without trouble.
inline constexpr uint32_t kGuestMemoryBytes = 4 * 1024 * 1024;   // the arena
// Bulk staging, one writer each: the client writes the assets area, the guest the
// returns. Separate regions so neither test can mask a two-writer bug.
inline constexpr uint32_t kAssetsBytes  = 4 * 1024 * 1024;
inline constexpr uint32_t kReturnsBytes = 4 * 1024 * 1024;

// The region the fixture reserves for the guest, so a test can check
// clockwork did not write into it.
const uint8_t* guestMemory();   // the arena
uint8_t*       assets();         // client writes, guest reads
const uint8_t* returns();        // guest writes, client reads
// One word of the engine's metrics block, by its offset (metrics_schema.h),
// as a client reads it (clockwork_client_metrics) — never the engine's own
// pointer to it.
uint32_t metricWord(uint32_t offset);

// The NTP instant the fixture calls frame 0. There is no real-time clock in
// play: the fixture self-clocks from a base NTP + frames/rate exactly as a
// self-driven host does, so a test that wants to schedule something can name
// the exact NTP time a given absolute frame will be rendered at. The base is
// the NTP epoch until another host ticks the engine on the real wall clock
// (ticked()); the engine's clock never goes backwards, so at the next boot()
// the fixture rebases onto the engine's published sample clock and its frame
// times are exact again.
inline constexpr double   kEpochNtp    = 2208988800.0;
double baseNtp();

// The NTP time at which absolute frame `frame` is rendered.
inline double ntpAtFrame(uint64_t frame) {
    return baseNtp() + static_cast<double>(frame) / kSampleRate;
}

// The engine's clock as it last published it: the NTP time of the first
// frame of the last block rendered, by whichever host rendered it (0 before
// the first). What a DSP's block_time comes from.
double publishedNtp();

// Boot clockwork if it is not already up; returns the block size it settled
// on. Safe to call from every test case — only the first call does anything.
uint32_t boot();

// The fixture's core (clockwork_core.h), made at the first boot(): for a
// case that calls a lanes.h entry point that takes it.
ClockworkCore* core();

// Boot, then retire every parameter by whoever holds it: the table outlives a
// case, so one that defines parameters starts here, whatever ran before it.
void clearParams();

// Render one block. Returns the absolute frame index of its FIRST sample, so
// out[ch][i] corresponds to stream position (returned + i).
uint64_t tick();
// A test that ticked the engine by another path (clockwork_embed_render)
// says so, so this fixture's frame count stays the engine's, and the next
// boot() rebases the fixture's timeline onto the engine's clock (ntpAtFrame).
void ticked(uint64_t frames);

// The stream position the next tick() renders from.
uint64_t position();

// A new DSP instance over the engine that is up — destroy_dsp + rebuild_dsp,
// what a cold device switch does — and the stream position its first block
// will have. For a case that asserts on what the DSP renders: an instance
// keeps state of its own (the placeholder counts frames from its creation,
// and holds whatever pulse it was last told), and the fixture is one engine
// for the whole process, so a case that assumes the instance it finds is the
// one that booted is assuming the order the suite ran in.
uint64_t freshDsp();

// Re-init over the memory the engine ran in: clockwork_init again, on the
// arena that is up, with the fixture's own regions — what a page does when it
// reloads its worklet over the same memory, and what a host does when its
// device comes back. `config` stands in for the guest's config block. A case
// that calls this with other values calls it again with the fixture's own
// before it ends.
void comeBack(double rate = kSampleRate, uint32_t block = kBufLength,
              uint32_t inputs = kInChannels, uint32_t outputs = kOutChannels,
              const uint32_t (&config)[4] = kGuestConfigSlots);

// The DSP's own index for a frame this fixture rendered at `streamFrame`:
// frames since the last freshDsp(). What the placeholder's pulse is a
// function of, and so what a case checking that pulse counts in.
uint64_t dspFrame(uint64_t streamFrame);

// One frame off an egress ring.
struct EgressFrame {
    uint32_t             token = 0;
    uint32_t             seq      = 0;
    bool                 decodes  = true;   // by the parser clients read with (clockwork-osc)
    std::vector<uint8_t> data;
};

// One core the fixture boots and drives, with its own guest memory, assets
// and returns, and its own timeline: frame 0 at kEpochNtp, each block on by
// its frames. The free functions below are the default lane's. A lane
// asserts nothing as it runs, so any thread may run it, one at a time: each
// frame it drains says whether it decodes, for the caller to check.
class Lane {
public:
    // `guestBulkBytes`, when not 0, sizes the guest's bulk memory below the
    // profile's figure (clockwork_set_guest_bulk_bytes): for a case that runs
    // many lanes at once, as the guest's pool's census does not depend on it.
    // `profile`: the sizes its arena is laid out from; the target's own
    // with none.
    explicit Lane(size_t guestBulkBytes = 0, const ClockworkProfile* profile = nullptr);
    ~Lane();
    Lane(const Lane&) = delete;
    Lane& operator=(const Lane&) = delete;

    ClockworkCore* core() const { return mCore; }
    uint32_t block() const { return mBlockSize; }
    uint64_t position() const { return mSamplePos; }
    double   baseNtp() const { return mBaseNtp; }
    double   ntpAt(uint64_t frame) const { return mBaseNtp + static_cast<double>(frame) / kSampleRate; }
    uint64_t dspFrame(uint64_t streamFrame) const { return streamFrame - mDspOrigin; }

    const uint8_t* guestMemory() const;
    uint8_t*       assets();
    const uint8_t* returns() const;

    // As the free functions of the same names say, for this lane.
    uint64_t tick();
    uint64_t freshDsp();
    void comeBack(double rate = kSampleRate, uint32_t block = kBufLength,
                  uint32_t inputs = kInChannels, uint32_t outputs = kOutChannels,
                  const uint32_t (&config)[4] = kGuestConfigSlots);
    std::vector<EgressFrame> drainRt();
    std::vector<EgressFrame> drainNrt();
    bool ingress(const uint8_t* osc, uint32_t len, uint32_t token = 0);
    double publishedNtp() const;
    // One metric word, as a client reads it; false when there is none there.
    bool metricWord(uint32_t offset, uint32_t& word) const;
    void ticked(uint64_t frames);
    void resumeIfTicked();

private:
    struct Buffers;
    void init(double rate, uint32_t block, uint32_t inputs, uint32_t outputs, const uint32_t (&config)[4]);
    ClockworkClient* openClient() const;
    std::vector<EgressFrame> drain(uint32_t (*from)(ClockworkCore*, ClockworkEgressFn, void*, uint32_t));

    std::unique_ptr<Buffers> mBuffers;
    ClockworkCore* mCore = nullptr;
    uint32_t mBlockSize = 0;
    uint64_t mSamplePos = 0;
    uint64_t mDspOrigin = 0;   // the position when the instance was last made
    double   mBaseNtp   = kEpochNtp;
    bool     mResume    = false;   // another host rendered since this lane last ticked (ticked())
};

// The default lane: the one the free functions drive, made at the first ask.
Lane& defaultLane();

// The drops the default lane's engine has counted and not yet written to its log (log_drops, audio_processor.cpp),
// as text, or "" for none and for a lane no case has made. They are then marked as written.
//
// The lane outlives a case, and a line a case leaves owed comes out in the first block of whichever case runs
// next. LanesFixture.cpp asks this when each case ends and fails the run on a case that leaves one, so the case at
// fault is named in any order. A case that makes the engine drop something takes the line itself, with
// takeDropLine.
std::string takeOwedDropLines();

// Ticks the default lane until the engine's log line about a drop is out, and returns the line. `what` is what was
// dropped, as the line names it: "repl" for a reply or replies, "timed bundle". The engine writes the line in the
// first block that has room for it, a second of block time at most after its last line about that count. Fails the
// case if no line comes in two seconds of blocks.
std::string takeDropLine(const char* what);

// Drain everything currently on the RT egress ring.
std::vector<EgressFrame> drainRt();
// Drain everything currently on the NRT egress ring.
std::vector<EgressFrame> drainNrt();

// Write one OSC packet into the IN ring. Returns false when the ring is full.
bool ingress(const uint8_t* osc, uint32_t len, uint32_t token = 0);

// Tick until a frame with OSC address `address` has been drained, or until
// `maxBlocks` blocks have gone by. Returns EVERYTHING drained across those
// blocks, so a test can assert on what else came out too. Pass nullptr for
// `address` to simply tick `maxBlocks` and collect.
std::vector<EgressFrame> tickUntil(int maxBlocks, const char* address);

} // namespace lanes_test
