// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron
/*
 * TimeSource.h — the audio thread's time, one shape on every target.
 *
 * The monotonic sample counter, anchored to a wall clock: each block runs one
 * IIR step (updateAudioThreadNTP) toward the wall time the HOST hands over
 * with the block — native's callback reads its own wall clock, the worklet
 * passes Date.now(), an embedded host its own — and now() returns the latest
 * value. Everything is scheduled against this clock, so the IIR's pull is
 * bounded (kClockSlewPerBlock, a few µs a block: more than crystals drift
 * by) and what is already scheduled stays where its sender put it. A host that
 * renders several blocks for one request passes each the same wall reading;
 * a block that repeats the previous reading is timed from it by the audio
 * rendered since, so each block is compared with its own time. An anchor is
 * one reading, out by up to a render burst where the host reads Date.now(),
 * so it settles: the clock holds the reading for kAnchorSettleBlocks, then
 * moves once to the median of the readings meanwhile, and the bound holds it
 * from there. A settle that would move it back slows it instead, and is over
 * when the slowing is; the clock says when, how far it moved and in how many
 * blocks (settled), as what was scheduled before then lands off by that move.
 * The clock never steps on a wall reading: a wall set forward is
 * followed at the bound, as one set back is. A gap — no block rendered while
 * time passed — is the host's to see, against the audio it rendered
 * (clockwork_audio_back). The block back does not say which kind it is: a
 * thread that froze renders what it missed in the blocks to come, and the
 * clock it had is right; a context suspended or a sleep loses it, and the
 * clock is behind by the gap. So the clock goes on from its samples and
 * settles afresh (settleAfresh): the window starts again while the audio is
 * catching up (kCatchUpSeconds), and its median then moves the clock by what
 * was lost, once, or by nothing. The audio thread anchors itself on its
 * first block, and a host at its audio start; nothing else writes its time,
 * so no block reads an anchor another
 * writer is half-way through (a start and a drift written into the arena in
 * separate steps let a new worklet over the same memory publish a mix of
 * old and new and step the clock back). Time never goes back: a reset has a
 * floor, the clock the arena already carries (ClockworkClock::floorRenderNtp),
 * and the bound is far under a block.
 *
 * Freewheel mode bypasses the drift IIR and derives NTP purely from sample
 * position (deterministic for offline / accuracy tests).
 *
 * The host's global offset (the arena's clock-anchors region, a deliberate
 * shift for multi-system sync) is added to every answer, on every target.
 *
 * Depends only on the centralised double↔uint64 bit-cast — no JUCE, no
 * Ableton, no guest DSP. The Link-clock-domain block stamp
 * (LinkAudioHost::blockHostMicros) is the Link Audio host's own anchor, not
 * here. Dispatch is link-time-concrete (no vtable) so the audio-thread reads
 * stay inlinable and branch-free.
 */
#pragma once

#include "shared_memory.h"
#include "clock/clock_math.h"

#include <atomic>
#include <cstdint>

namespace clockwork {

// Rate-gates the wall-clock drift diagnostic. Steady-state jitter on VMs
// and Windows shared-mode WASAPI hovers right at the threshold, so a
// per-second limit still logs forever (thousands of lines per session);
// ASIO-grade callbacks stay below it and log nothing. A genuine step is
// reported immediately; a persisting condition at most once per minute.
// Audio-thread only — plain fields.
struct DriftLogGate {
    static constexpr double kThresholdSec   = 0.005;
    static constexpr double kMinIntervalSec = 60.0;

    // Returns true when a line should be emitted.
    bool offer(double driftSec, double wallNow) {
        const double mag = driftSec < 0.0 ? -driftSec : driftSec;
        if (mag <= kThresholdSec || wallNow - mLastLogNTP < kMinIntervalSec)
            return false;
        mLastLogNTP = wallNow;
        ++mReports;
        return true;
    }
    // Lines emitted so far.
    uint32_t reports() const { return mReports; }

private:
    double   mLastLogNTP{0.0};
    uint32_t mReports{0};
};

} // namespace clockwork

class TimeSource {
public:
    TimeSource() = default;
    TimeSource(const TimeSource&) = delete;
    TimeSource& operator=(const TimeSource&) = delete;
    ~TimeSource() = default;

    // The host's global offset word in the arena (milliseconds), added to
    // every answer. Bound as the clock enters service, before the audio
    // thread runs; null is 0.
    void bindGlobalOffset(const std::atomic<int32_t>* globalOffset) { mGlobalOffset = globalOffset; }

    // App-thread read: the latest audio-thread NTP. Before the first block,
    // the wall clock where there is one (native); 0 on the worklet.
    double now() const;
    // App-thread wall-clock NTP. The worklet has no wall clock of its own
    // and answers the last audio-thread NTP (0 before the first block).
    double wallNow() const;

    // Audio-thread time-base: one IIR step per block toward `wallNtp`, the
    // host's wall clock as it hands the block over, returning the NTP for
    // this block, never below the last block's (or the pure sample-derived
    // NTP in freewheel mode).
    double updateAudioThreadNTP(double samplePosition, double sampleRate, double wallNtp);
    // The host's wall clock at the last block, on this clock's scale (the
    // global offset added), and never before the block's own time. After a
    // gap it is ahead of the clock until the settle is over, so use this
    // to decide whether a bundle is overdue. The block's own time on a freewheeling clock, which
    // has no wall. Audio thread, after updateAudioThreadNTP.
    double blockWallNtp() const { return mBlockWallNtp; }
    // A drift step the last update found worth saying (DriftLogGate), in
    // seconds, taken once: the engine logs it on its core. 0 when none.
    // Audio thread, after updateAudioThreadNTP.
    double takeDriftReport() { const double d = mDriftToReport; mDriftToReport = 0.0; return d; }
    // Anchor afresh at `wallNtp`, and never below `floorNtp` (0: no floor):
    // the clock the arena already carries, so a new host over memory that is
    // up goes on from it. `renderedFrames`: the frames rendered so far on the
    // count being left, where a freewheel clock from an origin goes on from.
    void   resetAudioThreadTime(double samplePosition, double sampleRate, double wallNtp,
                                double renderedFrames = 0.0, double floorNtp = 0.0);
    // The audio is back after a gap: the clock goes on from its samples and
    // is judged against the wall again, as an anchor is. Counted as one
    // (anchors()), and unsettled until it is over. Audio thread.
    void   settleAfresh();
    // Whether a reset has anchored this clock yet.
    bool   anchored() const { return mBaseNTPBits.load(std::memory_order_relaxed) != 0; }
    // Cold boot: reset the clock to unanchored and clear the last published
    // time and the anchor and drift counters, as the arena it publishes into
    // is reset.
    void   unanchor() {
        mBaseNTPBits.store(0, std::memory_order_relaxed);
        mCurrentAudioThreadNTPBits.store(0, std::memory_order_release);
        mAnchors.store(0, std::memory_order_relaxed);
        mLastDriftUs.store(0, std::memory_order_relaxed);
        mSettleMoveUs.store(0, std::memory_order_relaxed);
        mSettleBlocks.store(0, std::memory_order_relaxed);
        mSettles.store(0, std::memory_order_release);
    }
    // For the metrics (publishClockMetrics): the clock against the host's
    // wall clock at the last block, microseconds, signed; and how many times
    // it has been anchored, or settled afresh after a gap, since boot.
    int32_t  lastDriftUs() const { return mLastDriftUs.load(std::memory_order_relaxed); }
    uint32_t anchors() const { return mAnchors.load(std::memory_order_relaxed); }
    // The settle (kAnchorSettleBlocks, kAnchorTakeUpShare): the anchor the
    // clock last settled on, counted as anchors() counts them; how far that
    // settle moved it, microseconds, positive on and negative back; and the
    // blocks from its anchor to the block it was over on. Settled from that
    // block until the next anchor. A freewheeling clock reads no wall, so has
    // nothing to settle: settled at its anchor, by nothing, in no blocks.
    // Written on the audio thread, the count last: a reader on another
    // thread that sees a count sees that settle's move and blocks, or a later
    // one's.
    uint32_t settles() const { return mSettles.load(std::memory_order_acquire); }
    int32_t  settleMoveUs() const { return mSettleMoveUs.load(std::memory_order_relaxed); }
    uint32_t settleBlocks() const { return mSettleBlocks.load(std::memory_order_relaxed); }
    bool     settled() const { return anchored() && settles() == anchors(); }
    // Lines the drift diagnostic has logged (audio-thread read; tests).
    uint32_t driftReports() const { return mDriftLogGate.reports(); }

    void   setFreewheelClock(bool enabled, double originNtp = 0.0);
    bool   freewheelClock() const;

    // Test boundary: when non-zero, the IIR reads this instead of the wall
    // time the host passes, so scenario tests (test_time_source.cpp) can
    // drive exact stall / rate-mismatch shapes against exact expected
    // answers. Costs one relaxed atomic load on the audio path; zero (the
    // default) = the host's.
    void setTestWallClock(double ntpSeconds) {
        mTestWallBits.store(clockwork::doubleToBits(ntpSeconds), std::memory_order_relaxed);
    }

private:
    double settledResidual() const;   // the median of an anchor's settling window
    void   settle(double moveSec, uint32_t blocks);   // the settle of the last anchor is over
    double wall(double hostWallNtp) const {
        const uint64_t bits = mTestWallBits.load(std::memory_order_relaxed);
        return bits ? clockwork::bitsToDouble(bits) : hostWallNtp;
    }
    double globalOffsetSeconds() const {
        const int32_t ms = mGlobalOffset ? mGlobalOffset->load(std::memory_order_relaxed) : 0;
        return ms ? (ms / 1000.0) : 0.0;   // exactly 0 without arithmetic, the common case
    }

    const std::atomic<int32_t>* mGlobalOffset{nullptr};
    std::atomic<uint64_t> mTestWallBits{0};
    std::atomic<int32_t>  mLastDriftUs{0};
    std::atomic<uint32_t> mAnchors{0};
    double                mDriftSmoothedSec{0.0};   // audio thread only
    // An anchor settling (kAnchorSettleBlocks): the residual at each block
    // since it, and how many so far; what a settle that would have moved the
    // clock back has still to take up by slowing (kAnchorTakeUpShare), and
    // the sample position at the last block, for the block's length. Audio
    // thread only.
    double                mSettleResidual[clockwork::kAnchorSettleBlocks]{};
    uint32_t              mSettleCount{clockwork::kAnchorSettleBlocks};
    double                mTakeUpSec{0.0};
    double                mSettleLowSec{0.0};       // the residual the window under way started on
    double                mBlockWallNtp{0.0};       // blockWallNtp(). Audio thread only.
    // The settle under way: the move the window's last block chose, and the
    // blocks since the anchor. Audio thread only.
    double                mSettleMoveSec{0.0};
    uint32_t              mBlocksSinceAnchor{0};
    // The settle last over (settles()).
    std::atomic<uint32_t> mSettles{0};
    std::atomic<int32_t>  mSettleMoveUs{0};
    std::atomic<uint32_t> mSettleBlocks{0};
    double                mLastSamplePos{0.0};
    // The rate of the count of frames the clock was last given a block of:
    // what the frames rendered on it were rendered at. Audio thread only.
    double                mCountRate{0.0};
    // IIR-smoothed audio-thread NTP. Bit-pattern in uint64 because
    // std::atomic<double> isn't lock-free everywhere.
    std::atomic<uint64_t> mBaseNTPBits{0};
    std::atomic<uint64_t> mCurrentAudioThreadNTPBits{0};
    // When true, updateAudioThreadNTP skips the wall-clock drift IIR and
    // returns a pure sample-derived NTP (deterministic; see setFreewheelClock).
    std::atomic<bool>     mFreewheelClock{false};
    // With it, the NTP frame 0 is heard at, in place of the wall clock at a
    // reset (0: the wall clock); and whether the clock has started from it,
    // after which a reset goes on from where the rendering ended.
    std::atomic<uint64_t> mFreewheelOriginBits{0};
    std::atomic<bool>     mFreewheelAnchored{false};
    // Drift-step reporting state (audio-thread only).
    // The last distinct wall reading a block was given, and the sample position
    // of that block (updateAudioThreadNTP). Audio thread only.
    double                  mWallReading{0.0};
    double                  mWallReadingSamples{0.0};
    clockwork::DriftLogGate mDriftLogGate;
    double                  mDriftToReport{0.0};
};
