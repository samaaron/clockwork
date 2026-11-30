// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_render_verb.cpp — "/clockwork/render": render N frames for a client.
 *
 * An engine with no audio source (Config::manualAudioPump) renders only on
 * request: a host in the same process calls pumpAudioBlock(), and a client over
 * a transport sends "/clockwork/render <frames>" and gets a reply once those
 * frames are rendered. With Config::freewheelClock the clock counts rendered
 * frames instead of reading the wall clock, so the same commands give the same
 * audio on every run, whatever the machine's load. Tests that check a guest's
 * audio need that.
 *
 * These cases send packets through ingest() and read replies from the reply
 * egress, as a client does. None of them calls pumpAudioBlock() itself.
 */
#include "EngineFixture.h"
#include "OscTestUtils.h"
#include "clockwork_prefix.h"

#include <catch2/catch_test_macros.hpp>
#include <atomic>
#include <chrono>
#include <thread>

using engine_test::Engine;

namespace {

// Waits for a reply with this address without rendering anything. These cases
// count the blocks the verb renders, and Engine::reply would pump while waiting.
// The timeout only guards against a hang.
bool awaitReply(Engine& e, const char* address, osc_test::ParsedReply& out, double timeoutSec = 5.0) {
    const auto deadline = std::chrono::steady_clock::now()
                        + std::chrono::milliseconds(static_cast<int>(timeoutSec * 1000));
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard<std::mutex> lock(e.mu);
            for (auto it = e.replies.begin(); it != e.replies.end(); ++it) {
                if (osc_test::parseAddress(it->data(), static_cast<uint32_t>(it->size())) == address) {
                    out = osc_test::parseReply(it->data(), static_cast<uint32_t>(it->size()));
                    e.replies.erase(it);
                    return true;
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

uint32_t blocksRendered(Engine& e) {
    return e.engine.processor().processCount.value.load(std::memory_order_acquire);
}

void render(Engine& e, int32_t frames, int32_t token) {
    const auto pkt = osc_test::message(CLOCKWORK_SYS("render"), frames, token);
    e.engine.ingest(pkt.ptr(), pkt.size(), 0);
}

}  // namespace

TEST_CASE("render renders whole blocks covering the frames requested and replies with the count",
          "[engine][render][clockwork_sys]") {
    Engine e;
    const uint32_t block  = clockwork_block_size(e.engine.core());
    const uint32_t before = blocksRendered(e);

    render(e, static_cast<int32_t>(block * 10 + 1), 77);   // one frame into an eleventh block

    osc_test::ParsedReply r;
    REQUIRE(awaitReply(e, CLOCKWORK_SYS("render.reply"), r));
    CHECK(r.argInt(0) == static_cast<int32_t>(block * 11));
    CHECK(r.argInt(1) == 77);
    CHECK(blocksRendered(e) - before == 11);
}

TEST_CASE("render of 0 frames renders no block and still replies",
          "[engine][render][clockwork_sys]") {
    Engine e;
    const uint32_t before = blocksRendered(e);

    render(e, 0, 5);

    osc_test::ParsedReply r;
    REQUIRE(awaitReply(e, CLOCKWORK_SYS("render.reply"), r));
    CHECK(r.argInt(0) == 0);
    CHECK(r.argInt(1) == 5);
    CHECK(blocksRendered(e) == before);
}

TEST_CASE("two renders sent back to back run in order, each rendering all its frames",
          "[engine][render][clockwork_sys]") {
    Engine e;
    const uint32_t block  = clockwork_block_size(e.engine.core());
    const uint32_t before = blocksRendered(e);

    render(e, static_cast<int32_t>(block * 3), 1);
    render(e, static_cast<int32_t>(block * 5), 2);

    osc_test::ParsedReply first, second;
    REQUIRE(awaitReply(e, CLOCKWORK_SYS("render.reply"), first));
    REQUIRE(awaitReply(e, CLOCKWORK_SYS("render.reply"), second));
    CHECK(first.argInt(1) == 1);
    CHECK(second.argInt(1) == 2);
    CHECK(blocksRendered(e) - before == 8);
}

// beforeRenderedBlock is where a host finishes work audio depends on (SuperSonic's
// file loads), so it must run before every block the verb renders.
TEST_CASE("render calls Config::beforeRenderedBlock before each block it renders",
          "[engine][render][clockwork_sys]") {
    std::atomic<uint32_t> called{0};
    std::atomic<uint32_t> blocksAtLastCall{0};
    Engine* engine = nullptr;
    Engine e([&](ClockworkEngine::Config& cfg) {
        cfg.beforeRenderedBlock = [&] {
            called.fetch_add(1);
            if (engine) blocksAtLastCall.store(blocksRendered(*engine));
        };
    });
    engine = &e;
    const uint32_t block  = clockwork_block_size(e.engine.core());
    const uint32_t before = blocksRendered(e);
    called.store(0);

    render(e, static_cast<int32_t>(block * 4), 9);

    osc_test::ParsedReply r;
    REQUIRE(awaitReply(e, CLOCKWORK_SYS("render.reply"), r));
    CHECK(called.load() == 4);
    CHECK(blocksAtLastCall.load() == before + 3);   // the last call came before the fourth block, not after it
}

TEST_CASE("render is refused when the engine renders from a device or a timer",
          "[engine][render][clockwork_sys]") {
    Engine e([](ClockworkEngine::Config& cfg) { cfg.manualAudioPump = false; });   // the headless timer renders

    render(e, 4800, 3);

    osc_test::ParsedReply r;
    REQUIRE(awaitReply(e, CLOCKWORK_SYS("error"), r));
    CHECK(r.argString(0) == CLOCKWORK_SYS("render"));
}

TEST_CASE("render is refused when the frame count is missing or negative",
          "[engine][render][clockwork_sys]") {
    Engine e;
    const uint32_t before = blocksRendered(e);

    const auto bare = osc_test::message(CLOCKWORK_SYS("render"));
    e.engine.ingest(bare.ptr(), bare.size(), 0);
    osc_test::ParsedReply r;
    REQUIRE(awaitReply(e, CLOCKWORK_SYS("error"), r));
    CHECK(r.argString(0) == CLOCKWORK_SYS("render"));

    render(e, -1, 4);
    REQUIRE(awaitReply(e, CLOCKWORK_SYS("error"), r));
    CHECK(blocksRendered(e) == before);
}
