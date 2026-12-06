// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_in_arrivals.cpp — the engine records when it took each message off the in ring.
 *
 * A block that takes messages writes one record in the arena (shared_memory.h, RingTimeRecord): the sequence number of
 * the last message it took, and the block's time on the engine's clock. A reader that holds a message's sequence number
 * finds from the records which block took it. That is how a log of what was sent to the engine gives each bundle's
 * lead time (its time tag less the time of the block that took it) to the block, however late the reader looks.
 *
 * The engine is the fixture's: no device, the test renders each block itself, and the engine's clock is the sample
 * count.
 */
#include "EngineFixture.h"
#include "OscTestUtils.h"
#include "clockwork_client.h"
#include "lanes/lanes.h"
#include "shared_memory.h"

#include <catch2/catch_test_macros.hpp>

namespace {

using engine_test::Engine;

// An engine, a client of it, and its arrivals read where they lie.
struct Sender {
    Engine e;
    uint8_t* const base = static_cast<uint8_t*>(clockwork_lanes_base(e.engine.core()));
    const RingCursors* const cursors = clockwork::cursors_in(base, clockwork::kDefaultLayout);
    const RingTimesHeader* const header =
        reinterpret_cast<const RingTimesHeader*>(base + clockwork::kDefaultLayout.in_arrivals_start);
    ClockworkClient* client = nullptr;
    const osc_test::Packet ping = osc_test::message("/dummy/ping");

    Sender() {
        ClockworkStatus st = CLOCKWORK_E_ARG;
        client = clockwork_client_open_memory(base, clockwork::kDefaultLayout.arena_bytes, &st);
        REQUIRE(st == CLOCKWORK_OK);
        REQUIRE(clockwork::kDefaultLayout.in_arrivals_start != 0u);
        e.pump(0.01);   // the boot's messages are taken before a case counts
    }
    ~Sender() { clockwork_client_close(client); }

    uint64_t count() const { return header->count.load(std::memory_order_acquire); }
    // Record number `i`, counting from the first one written.
    const RingTimeRecord& record(uint64_t i) const {
        return reinterpret_cast<const RingTimeRecord*>(header + 1)[i % RING_TIMES_CAPACITY];
    }
    // The sequence number the next message written to the in ring takes.
    uint32_t nextSequence() const { return static_cast<uint32_t>(cursors->in_sequence.load()); }
    void send(int messages) {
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

TEST_CASE("in arrivals: a block that takes messages records the last one's sequence number and the block's time, and a block that takes none records nothing",
          "[engine][arrivals]") {
    Sender s;
    REQUIRE(s.header->capacity == RING_TIMES_CAPACITY);
    const uint64_t before = s.count();

    const uint32_t first = s.nextSequence();
    s.send(3);
    const uint64_t took = s.block();
    REQUIRE(s.count() == before + 1);
    CHECK(s.record(before).sequence.load() == first + 2u);
    CHECK(s.record(before).ntp.load() == took);

    s.block();   // nothing was sent
    CHECK(s.count() == before + 1);

    const uint32_t fourth = s.nextSequence();
    s.send(1);
    const uint64_t tookLater = s.block();
    REQUIRE(s.count() == before + 2);
    CHECK(s.record(before + 1).sequence.load() == fourth);
    CHECK(s.record(before + 1).ntp.load() == tookLater);
    CHECK(tookLater > took);
}

TEST_CASE("in arrivals: a block takes 32 messages at most, and the block that takes the rest records them",
          "[engine][arrivals]") {
    Sender s;
    const uint64_t before = s.count();
    const uint32_t first = s.nextSequence();
    s.send(40);

    const uint64_t took = s.block();
    REQUIRE(s.count() == before + 1);
    CHECK(s.record(before).sequence.load() == first + 31u);
    CHECK(s.record(before).ntp.load() == took);

    const uint64_t tookRest = s.block();
    REQUIRE(s.count() == before + 2);
    CHECK(s.record(before + 1).sequence.load() == first + 39u);
    CHECK(s.record(before + 1).ntp.load() == tookRest);
}

TEST_CASE("in arrivals: the newest records are kept, each written over the one a capacity before it",
          "[engine][arrivals]") {
    Sender s;
    const uint64_t before = s.count();
    const uint32_t first = s.nextSequence();
    const uint32_t blocks = RING_TIMES_CAPACITY + 3u;
    uint64_t took = 0;
    for (uint32_t i = 0; i < blocks; ++i) {
        s.send(1);
        took = s.block();
    }
    REQUIRE(s.count() == before + blocks);
    // The newest, and the three that share a slot with the first three of this case.
    CHECK(s.record(before + blocks - 1).sequence.load() == first + blocks - 1u);
    CHECK(s.record(before + blocks - 1).ntp.load() == took);
    for (uint32_t i = 0; i < 3; ++i)
        CHECK(s.record(before + i).sequence.load() == first + RING_TIMES_CAPACITY + i);
}
