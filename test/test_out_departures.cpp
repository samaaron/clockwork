// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_out_departures.cpp — the engine records when it wrote each message to the RT out ring.
 *
 * A reply the guest writes inside a block (scsynth's /n_end when a node ends, a /done) carries no time, and a client
 * reads it some blocks later, on another thread. A block that writes messages to the RT out ring writes one record in
 * the arena (shared_memory.h, RingTimeRecord): the sequence number of the last message it wrote, and the block's time
 * on the engine's clock. A reader that holds a reply's sequence number finds from the records which block wrote it,
 * however late it looks. The records are the in ring's arrivals (test_in_arrivals.cpp) for the other direction.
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

namespace {

using engine_test::Engine;

// An engine, a client of it, and its departures read where they lie.
struct Replier {
    Engine e;
    uint8_t* const base = static_cast<uint8_t*>(clockwork_lanes_base(e.engine.core()));
    const RingCursors* const cursors = clockwork::cursors_in(base, clockwork::kDefaultLayout);
    const RingTimesHeader* const header =
        reinterpret_cast<const RingTimesHeader*>(base + clockwork::kDefaultLayout.out_departures_start);
    ClockworkClient* client = nullptr;
    const osc_test::Packet ping = osc_test::message("/dummy/ping");

    Replier() {
        ClockworkStatus st = CLOCKWORK_E_ARG;
        client = clockwork_client_open_memory(base, clockwork::kDefaultLayout.arena_bytes, &st);
        REQUIRE(st == CLOCKWORK_OK);
        REQUIRE(clockwork::kDefaultLayout.out_departures_start != 0u);
        e.pump(0.01);   // the boot's messages are written before a case counts
    }
    ~Replier() { clockwork_client_close(client); }

    uint64_t count() const { return header->count.load(std::memory_order_acquire); }
    // Record number `i`, counting from the first one written.
    const RingTimeRecord& record(uint64_t i) const {
        return reinterpret_cast<const RingTimeRecord*>(header + 1)[i % RING_TIMES_CAPACITY];
    }
    // The sequence number the next message written to the RT out ring takes.
    uint32_t nextSequence() const { return static_cast<uint32_t>(cursors->out_sequence.load()); }
    void ping_n(int messages) {
        for (int i = 0; i < messages; ++i)
            REQUIRE(clockwork_client_send(client, ping.ptr(), ping.size(), 0) == CLOCKWORK_OK);
    }
    // Renders one block and returns its time.
    uint64_t block() {
        e.engine.pumpAudioBlock();
        return clockwork_block_time(e.engine.core()).ntp;
    }
};

}  // namespace

TEST_CASE("out departures: a block that writes replies records the last one's sequence number and the block's time, and a block that writes none records nothing",
          "[engine][departures]") {
    Replier r;
    REQUIRE(r.header->capacity == RING_TIMES_CAPACITY);
    const uint64_t before = r.count();

    const uint32_t first = r.nextSequence();
    r.ping_n(3);
    const uint64_t wrote = r.block();
    REQUIRE(r.nextSequence() == first + 3u);   // three pongs, written in the block that took the pings
    REQUIRE(r.count() == before + 1);
    CHECK(r.record(before).sequence.load() == first + 2u);
    CHECK(r.record(before).ntp.load() == wrote);

    r.block();   // nothing was sent, so nothing is answered
    REQUIRE(r.nextSequence() == first + 3u);
    CHECK(r.count() == before + 1);

    r.ping_n(1);
    const uint64_t wroteLater = r.block();
    REQUIRE(r.count() == before + 2);
    CHECK(r.record(before + 1).sequence.load() == first + 3u);
    CHECK(r.record(before + 1).ntp.load() == wroteLater);
    CHECK(wroteLater > wrote);
}

TEST_CASE("out departures: the newest records are kept, each written over the one a capacity before it",
          "[engine][departures]") {
    Replier r;
    const uint64_t before = r.count();
    const uint32_t first = r.nextSequence();
    const uint32_t blocks = RING_TIMES_CAPACITY + 3u;
    uint64_t wrote = 0;
    for (uint32_t i = 0; i < blocks; ++i) {
        r.ping_n(1);
        wrote = r.block();
    }
    REQUIRE(r.count() == before + blocks);
    // The newest, and the three that share a slot with the first three of this case.
    CHECK(r.record(before + blocks - 1).sequence.load() == first + blocks - 1u);
    CHECK(r.record(before + blocks - 1).ntp.load() == wrote);
    for (uint32_t i = 0; i < 3; ++i)
        CHECK(r.record(before + i).sequence.load() == first + RING_TIMES_CAPACITY + i);
}
