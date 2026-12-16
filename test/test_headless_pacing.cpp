// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_headless_pacing.cpp — the headless driver on a clock the case owns.
 *
 * The headless driver is the engine's audio clock when there is no device:
 * every block it renders moves time forward by a block, and everything
 * scheduled is scheduled against that. Its pacing runs on OS timers, which
 * wake late on a starved machine, a laptop on battery, a loaded CI runner.
 * A driver that drops the backlog on every late wake and renders one block
 * per wake runs the engine's clock at a fraction of real time.
 *
 * These cases hand the driver a FakePacer and say exactly when it wakes,
 * so the rule is pinned without a timer in sight: a late wake under the
 * clock's own gap threshold (kClockStepSeconds) renders everything owed and
 * time stays on the wall; a wake past it drops the backlog and the clock
 * steps, as it does for a sleep.
 */
#include <catch2/catch_test_macros.hpp>
#include "EngineFixture.h"
#include "FakePacer.h"
#include "HeadlessDriver.h"
#include "clock/clock_math.h"
#include "clockwork_client.h"

#include <chrono>
#include <cmath>
#include <memory>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace {

constexpr int64_t kBlockNs = 1'000'000'000LL * 128 / 48000;   // the fixture's block: 2.667 ms

struct Paced {
    std::shared_ptr<FakePacer> pacer = std::make_shared<FakePacer>();
    EngineFixture fix;

    // The engine boots on a free-running pacer; then the case takes the time.
    // How many blocks the boot rendered depends on how fast the machine ran
    // it, and the clock's anchor settles over kAnchorSettleBlocks of them and
    // takes up its residual over more (TimeSource.h): a case that wakes the
    // driver late inside that window sees a different clock each run. So
    // every case starts from a settled clock: a window and a half of on-time
    // wakes first.
    Paced() : fix(config(pacer)) {
        pacer->hold();
        REQUIRE(pacer->settle());
        for (uint32_t i = 0; i < clockwork::kAnchorSettleBlocks * 3 / 2; ++i) {
            pacer->advance(kBlockNs);
            REQUIRE(pacer->settle());
        }
    }

    static ClockworkEngine::Config config(const std::shared_ptr<FakePacer>& p) {
        auto cfg = EngineFixture::driverConfig();
        cfg.headlessPacer = p;
        return cfg;
    }

    uint32_t blocks() { return fix.engine().processor().processCount.value.load(std::memory_order_acquire); }

    // The engine's clock as a client reads it, against the pacer's wall.
    double clockBehindWall() {
        ClockworkClientSampleClock sc{};
        sc.struct_bytes = sizeof(sc);
        REQUIRE(clockwork_client_sample_clock(fix.engine().egressClient(), &sc) == CLOCKWORK_OK);
        return pacer->wallNtp() - sc.dac_ntp;
    }
};

} // namespace

TEST_CASE("HeadlessDriver: wakes on time render one block a period", "[HeadlessDriver][pacing]") {
    Paced p;
    const uint32_t before = p.blocks();
    for (int i = 0; i < 375; ++i) {
        p.pacer->advance(kBlockNs);
        REQUIRE(p.pacer->settle());
    }
    CHECK(p.blocks() - before == 375);
    CHECK(std::fabs(p.clockBehindWall()) < 2.0 * kBlockNs / 1e9);
}

TEST_CASE("HeadlessDriver: wakes 85 ms late still render every block, and the clock stays on the wall",
          "[HeadlessDriver][pacing]") {
    // A starved machine: every wake lands 85 ms past its deadline. The
    // blocks owed are rendered as a burst and time is not lost. Dropping
    // the backlog here would render one block per wake: a clock at a tenth
    // of real time.
    Paced p;
    const uint32_t before = p.blocks();
    const int64_t lateNs = 85'000'000;
    for (int i = 0; i < 12; ++i) {
        p.pacer->advance(lateNs);
        REQUIRE(p.pacer->settle());
    }
    const uint32_t owed = static_cast<uint32_t>(12 * lateNs / kBlockNs);   // 382
    const uint32_t got = p.blocks() - before;
    INFO("rendered " << got << " blocks of the " << owed << " a second of late wakes owes");
    CHECK(got + 1 >= owed);
    CHECK(got <= owed + 1);
    CHECK(std::fabs(p.clockBehindWall()) < 2.0 * kBlockNs / 1e9);
}

TEST_CASE("HeadlessDriver: a wake two seconds late drops the backlog and the clock steps to the wall",
          "[HeadlessDriver][pacing]") {
    // A sleep, or a thread held for longer than the clock's gap threshold:
    // replaying two seconds of blocks would be two seconds of audio in a
    // burst, so they are dropped, and the clock steps as the gap rule says.
    Paced p;
    const uint32_t before = p.blocks();
    p.pacer->advanceMs(2000);
    REQUIRE(p.pacer->settle());
    CHECK(p.blocks() - before <= 2);
    CHECK(std::fabs(p.clockBehindWall()) < 0.05);
}

TEST_CASE("HeadlessDriver: the catch-up rule is the clock's gap threshold", "[HeadlessDriver][pacing]") {
    // Pure: lag under kClockStepSeconds keeps the deadline (the loop catches
    // up); lag past it re-anchors to now (the backlog is dropped).
    const int64_t step = static_cast<int64_t>(clockwork::kClockStepSeconds * 1e9);
    const int64_t next = 1'000'000'000;
    CHECK(HeadlessDriver::cappedNextWake(next, next + step / 2) == next);
    CHECK(HeadlessDriver::cappedNextWake(next, next + step - 1) == next);
    CHECK(HeadlessDriver::cappedNextWake(next, next + step + 1) == next + step + 1);
    CHECK(HeadlessDriver::cappedNextWake(next, next - kBlockNs) == next);   // early: not a lag at all
}

TEST_CASE("HeadlessDriver: the Windows timer's due time is always relative, and never short of the deadline",
          "[HeadlessDriver][pacing]") {
    // Pure, so every platform checks it. The performance counter usually
    // ticks every 100 ns, so a driver catching up can have less than one
    // timer unit left to sleep: rounded down, that was a due time of 0.
    for (int64_t remaining = 1; remaining <= 200; ++remaining) {
        INFO(remaining << " ns left");
        const int64_t due = HeadlessDriver::waitableTimerDue(remaining);
        CHECK(due < 0);                        // relative
        CHECK(-due * 100 >= remaining);        // not short
        CHECK(-due * 100 < remaining + 100);   // and under a unit over
    }
    CHECK(HeadlessDriver::waitableTimerDue(kBlockNs) == -26'667);   // 2,666,666 ns
}

#if defined(_WIN32)
TEST_CASE("HeadlessDriver: the Windows pacer's clock is the steady clock, however long the machine has been up",
          "[HeadlessDriver][pacing]") {
    // Read between two looks at the steady clock, it lies between them.
    const auto steadyNs = [] {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    const auto pacer = systemPacer();
    const int64_t before = steadyNs();
    const int64_t now    = pacer->nowNs();
    const int64_t after  = steadyNs();
    CHECK(before <= now);
    CHECK(now <= after);
}

TEST_CASE("HeadlessDriver: Windows refuses a high-resolution timer a due time of 0, and takes the shortest one the pacer gives",
          "[HeadlessDriver][pacing]") {
    // Why waitableTimerDue rounds up. Nothing here waits for a timer.
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    REQUIRE(timer != nullptr);

    LARGE_INTEGER due;
    due.QuadPart = 0;
    const BOOL  zeroTaken = SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
    const DWORD zeroError = zeroTaken ? ERROR_SUCCESS : GetLastError();
    const DWORD zeroState = WaitForSingleObject(timer, 0);   // a look, not a wait

    due.QuadPart = HeadlessDriver::waitableTimerDue(1);
    const BOOL  shortestTaken = SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
    const DWORD shortestError = shortestTaken ? ERROR_SUCCESS : GetLastError();
    CloseHandle(timer);

    INFO("a due time of 0: taken " << zeroTaken << ", error " << zeroError << ", state " << zeroState);
    INFO("the shortest due time: error " << shortestError);
    CHECK_FALSE(zeroTaken);
    CHECK(zeroState == WAIT_TIMEOUT);   // never signalled: a wait on it would not end
    CHECK(shortestTaken);
}
#endif
