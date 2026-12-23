// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron
/*
 * TimeSource.cpp — the audio thread's time, one shape on every target
 * (TimeSource.h). The one difference between targets is where an app thread
 * reads a wall clock: native has one; the worklet has only what the audio
 * thread last said.
 */
#include "clock/TimeSource.h"
#include "clock/clock_math.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

using clockwork::bitsToDouble;
using clockwork::doubleToBits;

double TimeSource::now() const {
    const uint64_t bits = mCurrentAudioThreadNTPBits.load(std::memory_order_acquire);
#if CLOCKWORK_WORKLET_CLOCK
    return bits ? bitsToDouble(bits) : 0.0;
#else
    if (bits) return bitsToDouble(bits);
    // Before the first block. A freewheel clock from an origin answers with
    // the origin: it never reads the wall clock.
    const uint64_t origin = mFreewheelOriginBits.load(std::memory_order_relaxed);
    if (mFreewheelClock.load(std::memory_order_relaxed) && origin != 0)
        return bitsToDouble(origin) + globalOffsetSeconds();
    return wall(wallClockNTP()) + globalOffsetSeconds();
#endif
}

double TimeSource::wallNow() const {
#if CLOCKWORK_WORKLET_CLOCK
    return now();
#else
    return wall(wallClockNTP()) + globalOffsetSeconds();
#endif
}

// The median of the residuals an anchor's settling window gathered: a copy
// on the stack, partially sorted — bounded work, no allocation, on the audio
// thread once an anchor.
double TimeSource::settledResidual() const {
    double sorted[clockwork::kAnchorSettleBlocks];
    std::copy(std::begin(mSettleResidual), std::end(mSettleResidual), std::begin(sorted));
    double* const mid = std::begin(sorted) + clockwork::kAnchorSettleBlocks / 2;
    std::nth_element(std::begin(sorted), mid, std::end(sorted));
    return *mid;
}

// The last anchor's settle is over: its move and blocks first, then the count
// a reader checks (settles()), so one that sees the count sees them.
void TimeSource::settle(double moveSec, uint32_t blocks) {
    const double us = moveSec * 1e6;
    mSettleMoveUs.store(us > 2147483647.0 ? INT32_MAX : us < -2147483648.0 ? INT32_MIN : static_cast<int32_t>(std::lround(us)),
                        std::memory_order_relaxed);
    mSettleBlocks.store(blocks, std::memory_order_relaxed);
    mSettles.store(mAnchors.load(std::memory_order_relaxed), std::memory_order_release);
}

double TimeSource::updateAudioThreadNTP(double samplePosition, double sampleRate, double wallNtp) {
    const double sampleOffsetSec = samplePosition / sampleRate;
    mCountRate = sampleRate;
    const double global = globalOffsetSeconds();

    // Freewheel: pure sample-derived NTP, no wall-clock drift IIR. The headless
    // driver thread can be preempted on a busy machine; chasing that as "drift"
    // injects scheduling jitter a real device callback never sees. Deterministic
    // for offline/accuracy tests.
    if (mFreewheelClock.load(std::memory_order_relaxed)) {
        const double ntp = bitsToDouble(mBaseNTPBits.load(std::memory_order_relaxed)) + sampleOffsetSec + global;
        mCurrentAudioThreadNTPBits.store(doubleToBits(ntp), std::memory_order_release);
        mBlockWallNtp = ntp;
        // No wall read, so nothing to settle: settled on the block of its anchor.
        if (anchored() && mSettles.load(std::memory_order_relaxed) != mAnchors.load(std::memory_order_relaxed))
            settle(0.0, 0);
        return ntp;
    }

    //   sampleNTP = mBaseNTP + samplePosition / sampleRate
    //   drift     = wallNow - sampleNTP
    //   mBaseNTP += drift * 0.01   (low-pass converge ~1% per call)
    //   result    = mBaseNTP + samplePosition / sampleRate
    // A host fills one request with several blocks and passes each the wall
    // reading it took at the start. A block given the same reading as the one
    // before is later than it by the audio rendered since, so its wall time is
    // the reading plus that. Without this the comparison below swings by up to
    // a request's length within every request (40 ms at 2048 frames).
    double wallNow = wall(wallNtp);
    if (wallNow == mWallReading) {
        wallNow += (samplePosition - mWallReadingSamples) / sampleRate;
    } else {
        mWallReading = wallNow;
        mWallReadingSamples = samplePosition;
    }
    const double baseNTP = bitsToDouble(mBaseNTPBits.load(std::memory_order_relaxed));
    const double drift = wallNow - (baseNTP + sampleOffsetSec);

    // Surface timebase disturbances (wall-clock step/slew, callback stall):
    // a step is reported at once; a persisting condition at most once a
    // minute (DriftLogGate). Not while an anchor settles: its first reading
    // is expected to be off, and the median takes that up.
    const bool windowOver = mSettleCount >= clockwork::kAnchorSettleBlocks;
    if (windowOver && mDriftLogGate.offer(drift, wallNow)) mDriftToReport = drift;

    // What this block moves the clock against its samples by. An anchor
    // settling (kAnchorSettleBlocks): nothing, until the last block of the
    // window moves it once to the median of the window's readings — one
    // reading is out by up to a render burst where the host reads Date.now(),
    // the median of sixty-four within a millisecond, and a callback that
    // woke late is one vote. On, at once; back, never: an anchor that read
    // late (the clock ahead of the wall by a render burst — a context
    // filling its output buffer at start; a new worklet going on from the
    // floor the arena carries) is taken up by slowing, kAnchorTakeUpShare of
    // a block a block, so a reader never sees time go back and the clock is
    // on the wall within a few dozen blocks. Settled: the IIR's pull,
    // bounded (kClockSlewPerBlock) — everything is scheduled against this
    // clock, and moving it moves what is already scheduled. Real drift is
    // well under the bound and followed in full; a wall clock set back is
    // followed the same way; and as the bound is far under a block a reader
    // never sees time go back, whatever the wall did.
    const double blockSec = std::max(0.0, samplePosition - mLastSamplePos) / sampleRate;
    mLastSamplePos = samplePosition;
    double pull = 0.0;
    if (!windowOver) {
        // A new low: the audio is catching up with a freeze, each block
        // nearer the wall than the last, and the readings before this one
        // are the freeze's. The window starts again (kCatchUpSeconds).
        if (drift < mSettleLowSec - clockwork::kCatchUpSeconds) {
            mSettleLowSec = drift;
            mSettleCount = 0;
        }
        mSettleResidual[mSettleCount++] = drift;
        if (mSettleCount == clockwork::kAnchorSettleBlocks) {
            const double residual = settledResidual();
            mSettleMoveSec = residual;
            if (residual >= 0.0) pull = residual;
            else mTakeUpSec = -residual;
        }
    } else if (mTakeUpSec > 0.0) {
        const double step = std::min(mTakeUpSec, clockwork::kAnchorTakeUpShare * blockSec);
        mTakeUpSec -= step;
        pull = -step;
    } else {
        pull = std::clamp(drift * clockwork::kDriftIirGain,
                          -clockwork::kClockSlewPerBlock, clockwork::kClockSlewPerBlock);
    }
    const double newBaseNTP = baseNTP + pull;
    const double ntp = newBaseNTP + sampleOffsetSec + global;
    mBlockWallNtp = std::max(ntp, wallNow + global);
    // The clock against the wall, as the metrics show it: smoothed as the
    // clock itself is (one block's reading swings by a buffer where a browser
    // renders its quanta in bursts; the mean is what the clock follows), and
    // saturated into an int32 of microseconds.
    mDriftSmoothedSec += (-drift - mDriftSmoothedSec) * clockwork::kDriftIirGain;
    const double driftUs = mDriftSmoothedSec * 1e6;
    mLastDriftUs.store(driftUs > 2147483647.0 ? INT32_MAX : driftUs < -2147483648.0 ? INT32_MIN : static_cast<int32_t>(driftUs),
                       std::memory_order_relaxed);
    mBaseNTPBits.store(doubleToBits(newBaseNTP), std::memory_order_relaxed);
    mCurrentAudioThreadNTPBits.store(doubleToBits(ntp), std::memory_order_release);
    // The settle is over on the block the window's move is made in, or, for
    // one taken up by slowing, on the block the slowing ends in.
    if (mSettles.load(std::memory_order_relaxed) != mAnchors.load(std::memory_order_relaxed)) {
        ++mBlocksSinceAnchor;
        if (mSettleCount >= clockwork::kAnchorSettleBlocks && mTakeUpSec <= 0.0)
            settle(mSettleMoveSec, mBlocksSinceAnchor);
    }
    return ntp;
}

void TimeSource::resetAudioThreadTime(double samplePosition, double sampleRate, double wallNtp,
                                      double renderedFrames, double floorNtp) {
    mWallReading = 0.0;   // the sample count may start again: the next block's reading is a new one
    const double sampleOffsetSec = samplePosition / sampleRate;
    // A freewheel clock from an origin is the frames rendered since it, with
    // no wall clock in it at all: the first start puts frame 0 at the origin,
    // and every later one goes on from where the rendering ended (`renderedFrames`
    // on the old count), so a restart's frame 0 is the next instant, never the
    // origin again — time going back would hold everything scheduled. Those
    // frames are time at the rate they were rendered at, which a host that
    // has changed its rate is no longer at.
    const uint64_t originBits = mFreewheelOriginBits.load(std::memory_order_relaxed);
    double newBaseNTP = 0.0;
    if (mFreewheelClock.load(std::memory_order_relaxed) && originBits != 0) {
        newBaseNTP = mFreewheelAnchored.exchange(true, std::memory_order_relaxed)
            ? bitsToDouble(mBaseNTPBits.load(std::memory_order_relaxed))
                  + renderedFrames / (mCountRate > 0.0 ? mCountRate : sampleRate) - sampleOffsetSec
            : bitsToDouble(originBits);
    } else {
        newBaseNTP = wall(wallNtp) - sampleOffsetSec;
        // Floor: never below the sample clock already in the arena, nor
        // below this clock's own last published time. A host whose wall
        // clock reads earlier than that (a new worklet over the same memory,
        // an embedded host re-attaching, possibly at another sample rate,
        // which rebuilds the arena's sample clock, or a wall clock stepped
        // back) continues from the floor, so readers never see time go
        // backwards.
        const uint64_t lastBits = mCurrentAudioThreadNTPBits.load(std::memory_order_relaxed);
        const double   last     = lastBits ? bitsToDouble(lastBits) - globalOffsetSeconds() : 0.0;
        const double   floorAll = std::max(floorNtp, last);
        if (floorAll > 0.0 && newBaseNTP + sampleOffsetSec < floorAll)
            newBaseNTP = floorAll - sampleOffsetSec;
    }
    mBaseNTPBits.store(doubleToBits(newBaseNTP), std::memory_order_relaxed);
    mCurrentAudioThreadNTPBits.store(doubleToBits(newBaseNTP + sampleOffsetSec + globalOffsetSeconds()),
                                     std::memory_order_release);
    mLastSamplePos = samplePosition;
    settleAfresh();
}

void TimeSource::settleAfresh() {
    mDriftSmoothedSec = 0.0;
    mSettleCount = 0;   // over the blocks to come (updateAudioThreadNTP)
    mSettleLowSec = std::numeric_limits<double>::infinity();
    mTakeUpSec = 0.0;
    mSettleMoveSec = 0.0;
    mBlocksSinceAnchor = 0;
    mLastDriftUs.store(0, std::memory_order_relaxed);
    mAnchors.fetch_add(1, std::memory_order_relaxed);
}

void TimeSource::setFreewheelClock(bool enabled, double originNtp) {
    mFreewheelOriginBits.store(doubleToBits(originNtp), std::memory_order_relaxed);
    mFreewheelAnchored.store(false, std::memory_order_relaxed);
    mFreewheelClock.store(enabled, std::memory_order_relaxed);
}

bool TimeSource::freewheelClock() const {
    return mFreewheelClock.load(std::memory_order_relaxed);
}
