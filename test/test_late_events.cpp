// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_late_events.cpp — a timed event that comes due late. By default it
 * plays, late, and is counted late: clockwork never drops for lateness. A
 * host may set the latest a timed event may play
 * (clockwork_set_timed_event_late_limit_ms, 0 = any); a later one is then
 * dropped, counted as such — apart from the want-of-room drops — and said.
 *
 * The want-of-room drops: a timed event the store has no room for is dropped,
 * counted (scheduler_queue_dropped) and logged, a line a second of block time
 * at most, each giving the drops since the last line and the drops since boot
 * (log_drops, audio_processor.cpp).
 */
#include <catch2/catch_test_macros.hpp>

#include "EngineFixture.h"
#include "clockwork_client.h"
#include "lanes/lanes.h"
#include "metrics_schema.h"

#include <string>
#include <vector>

namespace {

// The engine's metrics block, as a client reads it (clockwork_client_metrics).
struct Counts { uint32_t lates, dropped, lateDropped; };
Counts counts(EngineFixture& fix) {
    std::vector<uint32_t> words(clockwork::metrics_schema::kMetricWords, 0);
    const uint32_t n = clockwork_client_metrics(fix.engine().egressClient(), words.data(), static_cast<uint32_t>(words.size()));
    REQUIRE(n > 64);
    return { words[8], words[5], words[64] };   // scheduler_lates, scheduler_queue_dropped, scheduler_late_dropped
}

ClockworkEngine::Config pumped() {
    auto cfg = EngineFixture::defaultConfig();
    cfg.manualAudioPump = true;
    cfg.freewheelClock  = true;
    return cfg;
}

// The engine's clock as a client reads it.
double clockNtp(EngineFixture& fix) {
    ClockworkClientSampleClock sc{};
    sc.struct_bytes = sizeof(sc);
    REQUIRE(clockwork_client_sample_clock(fix.engine().egressClient(), &sc) == CLOCKWORK_OK);
    return sc.dac_ntp;
}
uint64_t timetag(double ntp) { return static_cast<uint64_t>(ntp * 4294967296.0); }

int linesSaying(EngineFixture& fix, const char* text) {
    for (int i = 0; i < 20; ++i) fix.engine().controlPass();
    fix.pollUntil([] { return false; }, 100);
    int n = 0;
    for (const auto& line : fix.debugMessages())
        if (line.find(text) != std::string::npos) ++n;
    return n;
}

}  // namespace

TEST_CASE("late events: a timed event that comes due late plays, late, and is counted late; nothing is dropped "
          "for lateness by default", "[scheduler][late][engine]") {
    EngineFixture fix(pumped());   // its core's late limit is the default, 0: any lateness
    const Counts before = counts(fix);

    // Two seconds late already as it is sent.
    fix.send(osc_test::bundle(timetag(clockNtp(fix) - 2.0), { osc_test::message("/dummy/events/get") }));
    OscReply r;
    REQUIRE(fix.waitForReply("/dummy/events", r));
    const Counts after = counts(fix);
    CHECK(after.lates == before.lates + 1);
    CHECK(after.dropped == before.dropped);
    CHECK(after.lateDropped == before.lateDropped);
}

TEST_CASE("late events: with the latest a timed event may play set by the host, a later one is dropped, counted "
          "as such, and said", "[scheduler][late][engine]") {
    EngineFixture fix(pumped());
    clockwork_set_timed_event_late_limit_ms(fix.engine().core(), 500);
    const Counts before = counts(fix);
    OscReply r;

    // Within the limit: plays, late.
    fix.send(osc_test::bundle(timetag(clockNtp(fix) - 0.3), { osc_test::message("/dummy/events/get") }));
    REQUIRE(fix.waitForReply("/dummy/events", r));

    // Beyond it: dropped, counted as late and dropped (not as want of room), said once.
    fix.send(osc_test::bundle(timetag(clockNtp(fix) - 2.0), { osc_test::message("/dummy/events/get") }));
    CHECK_FALSE(fix.waitForReply("/dummy/events", r, 300));
    const Counts after = counts(fix);
    CHECK(after.lateDropped == before.lateDropped + 1);
    CHECK(after.dropped == before.dropped);
    CHECK(linesSaying(fix, "was dropped: the host allows 500 ms") == 1);

    // Back to any lateness: plays again.
    clockwork_set_timed_event_late_limit_ms(fix.engine().core(), 0);
    fix.send(osc_test::bundle(timetag(clockNtp(fix) - 2.0), { osc_test::message("/dummy/events/get") }));
    REQUIRE(fix.waitForReply("/dummy/events", r));
}

TEST_CASE("late events: timed events the store has no room for are dropped, counted, and logged a second apart at "
          "most, each line giving how many", "[scheduler][full][engine]") {
    EngineFixture fix(pumped());
    const Counts before = counts(fix);
    REQUIRE(before.dropped == 0u);

    // An hour ahead, so none comes due in this case. One a block until the store refuses one.
    const auto timed = osc_test::bundle(timetag(clockNtp(fix) + 3600.0), { osc_test::message("/dummy/events/get") });
    for (int sent = 0; sent < 100000 && counts(fix).dropped == 0u; ++sent) {
        fix.send(timed);
        fix.pumpBlock();
    }
    REQUIRE(counts(fix).dropped == 1u);
    // The line is written at the start of the next block.
    CHECK(linesSaying(fix, "ERROR: 1 timed bundle dropped: the scheduler is full (1 since start)") == 1);

    // Five more in the same second of block time: counted, and no second line yet.
    for (int i = 0; i < 5; ++i) fix.send(timed);
    fix.pumpBlock(4);
    CHECK(counts(fix).dropped == 6u);
    CHECK(linesSaying(fix, "dropped: the scheduler is full") == 1);

    // A second of blocks after the first line, one line gives all five.
    fix.pumpBlock(fix.blocksOfAudio(1000));
    CAPTURE(fix.debugMessagesDump());
    CHECK(linesSaying(fix, "ERROR: 5 timed bundles dropped: the scheduler is full (6 since start)") == 1);
    CHECK(linesSaying(fix, "dropped: the scheduler is full") == 2);

    // No further drop: no further line, however long the engine runs.
    fix.pumpBlock(fix.blocksOfAudio(2500));
    CHECK(linesSaying(fix, "dropped: the scheduler is full") == 2);
}

TEST_CASE("metrics history: a client reads what a counter did over the last second, through the API",
          "[metrics][history][engine]") {
    EngineFixture fix(pumped());
    fix.pumpBlock(fix.blocksOfAudio(1500));   // a second and a half of blocks, on the engine's own clock
    ClockworkClientMetricWindow w{};
    w.struct_bytes = sizeof w;
    // Blocks rendered (process_count, word 0): the last ten seconds hold the full second rendered.
    REQUIRE(clockwork_client_metrics_history(fix.engine().egressClient(), 0, 10, 0, &w) == CLOCKWORK_OK);
    CHECK(w.covered >= 2);
    CHECK(w.delta > 300);
    CHECK(w.last >= w.high);
    // A constant has no history.
    REQUIRE(clockwork_client_metrics_history(fix.engine().egressClient(), 0, 1, 42, &w) == CLOCKWORK_OK);
    CHECK(w.covered == 0);
    // Out of range asks are refused.
    CHECK(clockwork_client_metrics_history(fix.engine().egressClient(), 3, 1, 0, &w) == CLOCKWORK_OK);   // a level past the last: an empty window
    CHECK(w.covered == 0);
}

