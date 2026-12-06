// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_reply_time.cpp — a reply carries the engine's time when it was written.
 *
 * A reply the guest writes inside a block (scsynth's /n_end when a node ends, a /done) has no time in it, and a
 * client reads it some blocks later, on another thread. The engine writes its time into the reply's frame as it
 * writes the reply: the start of the block being rendered. A client gets it with the message
 * (clockwork_client.h, ClockworkClientMessage::ntp), the same however late it reads.
 *
 * The engine is the fixture's: no device, the test renders each block itself, and the engine's clock is the sample
 * count. The test guest answers each /dummy/ping with a /dummy/pong in the block that takes the ping.
 */
#include "EngineFixture.h"
#include "OscTestUtils.h"
#include "clockwork_client.h"
#include "lanes/lanes.h"
#include "shared_memory.h"

#include <catch2/catch_test_macros.hpp>

#include <cstring>

namespace {

using engine_test::Engine;

// How many of `messages` are /dummy/pong, and whether each of those has the time `ntp`.
struct Pongs { int count = 0; bool allAt = true; };
Pongs pongs(const ClockworkClientMessage* messages, uint32_t n, uint64_t ntp) {
    Pongs p;
    for (uint32_t i = 0; i < n; ++i) {
        if (messages[i].length < 12 || std::memcmp(messages[i].bytes, "/dummy/pong", 12) != 0) continue;
        ++p.count;
        p.allAt = p.allAt && messages[i].ntp == ntp;
    }
    return p;
}

// Renders one block of `e` and returns the block's time.
uint64_t block(Engine& e) {
    e.engine.pumpAudioBlock();
    return clockwork_block_time(e.engine.core()).ntp;
}

}  // namespace

TEST_CASE("reply time: a reply a client polls carries the time of the block that wrote it, however late it polls",
          "[engine][reply_time]") {
    // The host drives this engine's control and its thread is stopped, so the engine takes none of its replies and
    // this test's client takes them all.
    Engine e([](ClockworkEngine::Config& cfg) { cfg.hostDrivesControl = true; });
    e.hostControl.stop();
    uint8_t* const base = static_cast<uint8_t*>(clockwork_lanes_base(e.engine.core()));
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* client = clockwork_client_open_memory(base, clockwork::kDefaultLayout.arena_bytes, &st);
    REQUIRE(st == CLOCKWORK_OK);
    const auto ping = osc_test::message("/dummy/ping");
    ClockworkClientMessage messages[64];
    for (int i = 0; i < 4; ++i) block(e);
    while (clockwork_client_poll(client, messages, 64) > 0) {}   // the boot's replies

    // Two pongs written by one block, polled straight after it.
    for (int i = 0; i < 2; ++i) REQUIRE(clockwork_client_send(client, ping.ptr(), ping.size(), 0) == CLOCKWORK_OK);
    const uint64_t wrote = block(e);
    REQUIRE(wrote != 0u);
    Pongs got = pongs(messages, clockwork_client_poll(client, messages, 64), wrote);
    CHECK(got.count == 2);
    CHECK(got.allAt);

    // A pong polled five blocks after the block that wrote it.
    REQUIRE(clockwork_client_send(client, ping.ptr(), ping.size(), 0) == CLOCKWORK_OK);
    const uint64_t wroteLater = block(e);
    for (int i = 0; i < 5; ++i) block(e);
    got = pongs(messages, clockwork_client_poll(client, messages, 64), wroteLater);
    CHECK(got.count == 1);
    CHECK(got.allAt);
    CHECK(wroteLater > wrote);
    clockwork_client_close(client);
}

TEST_CASE("reply time: a tap on the egress gives each reply the time of the block that wrote it",
          "[engine][reply_time]") {
    // The engine's reader thread takes the replies here. A tap reads them where they lie, without taking them.
    Engine e;
    uint8_t* const base = static_cast<uint8_t*>(clockwork_lanes_base(e.engine.core()));
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* client = clockwork_client_open_memory(base, clockwork::kDefaultLayout.arena_bytes, &st);
    REQUIRE(st == CLOCKWORK_OK);
    e.pump(0.01);   // the boot's replies are written before the tap opens
    ClockworkClientTap* tap = clockwork_client_tap_open(client, CLOCKWORK_REGION_EGRESS, &st);
    REQUIRE(st == CLOCKWORK_OK);
    const auto ping = osc_test::message("/dummy/ping");
    for (int i = 0; i < 2; ++i) REQUIRE(clockwork_client_send(client, ping.ptr(), ping.size(), 0) == CLOCKWORK_OK);
    const uint64_t wrote = block(e);
    block(e);
    ClockworkClientMessage messages[16];
    const Pongs got = pongs(messages, clockwork_client_tap_poll(tap, messages, 16), wrote);
    CHECK(got.count == 2);
    CHECK(got.allAt);
    clockwork_client_tap_close(tap);
    clockwork_client_close(client);
}
