// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_guest_metrics.cpp — a guest's counters, in the engine's metrics.
 *
 * The metrics end with CLOCKWORK_GUEST_METRICS words that are the guest's. It sets one with DspHost::metric, and
 * clockwork names and reads none of them. They are part of the metrics block, so they reach every reader the
 * metrics reach, on every target: a client that maps the memory, a worklet's snapshot, a copy. What a counter
 * means is between the guest and its clients.
 *
 * The guest here is the dummy, whose /dummy/metric ,ii <slot> <value> calls DspHost::metric.
 */
#include "EngineFixture.h"
#include "OscTestUtils.h"
#include "clockwork_client.h"
#include "dsp_api.h"
#include "lanes/lanes.h"
#include "shared_memory.h"

#include <catch2/catch_test_macros.hpp>

namespace {

using engine_test::Engine;

static_assert(GUEST_METRICS_WORDS == CLOCKWORK_GUEST_METRICS, "the metrics hold as many counters as the boundary gives a guest");

// Sends the guest the message that sets counter `slot` to `value`, and renders blocks that take it.
void setCounter(Engine& e, int slot, int value) {
    const auto set = osc_test::message("/dummy/metric", slot, value);
    e.engine.sendOSC(set.ptr(), set.size());
    for (int i = 0; i < 4; ++i) e.engine.pumpAudioBlock();
}

}  // namespace

TEST_CASE("guest metrics: a counter the guest sets is in the engine's metrics, after clockwork's 80 words",
          "[engine][guest_metrics]") {
    Engine e;
    const PerformanceMetrics& m = e.engine.getMetrics();
    for (uint32_t i = 0; i < GUEST_METRICS_WORDS; ++i) REQUIRE(m.guest[i].load() == 0u);

    setCounter(e, 3, 4242);
    setCounter(e, 31, 7);
    CHECK(m.guest[3].load() == 4242u);
    CHECK(m.guest[31].load() == 7u);

    // A client reads them with the rest of the metrics: counter N is word 80 + N.
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = clockwork_client_open_memory(static_cast<uint8_t*>(clockwork_lanes_base(e.engine.core())),
                                                      clockwork::kDefaultLayout.arena_bytes, &st);
    REQUIRE(st == CLOCKWORK_OK);
    uint32_t words[METRICS_SIZE / 4] = {};
    REQUIRE(clockwork_client_metrics(c, words, METRICS_SIZE / 4) == METRICS_SIZE / 4);
    CHECK(words[80 + 3] == 4242u);
    CHECK(words[80 + 31] == 7u);
    clockwork_client_close(c);

    // Set again: the counter holds the new value.
    setCounter(e, 3, 5);
    CHECK(m.guest[3].load() == 5u);
}

TEST_CASE("guest metrics: a slot past the last counter is ignored", "[engine][guest_metrics]") {
    Engine e;
    const PerformanceMetrics& m = e.engine.getMetrics();
    setCounter(e, 0, 11);
    REQUIRE(m.guest[0].load() == 11u);
    setCounter(e, static_cast<int>(GUEST_METRICS_WORDS), 99);
    setCounter(e, 100000, 99);
    setCounter(e, -1, 99);
    for (uint32_t i = 1; i < GUEST_METRICS_WORDS; ++i) CHECK(m.guest[i].load() == 0u);
    CHECK(m.guest[0].load() == 11u);
}
