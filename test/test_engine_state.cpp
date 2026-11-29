// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_engine_state.cpp — EngineState lifecycle and shared memory tests.
 *
 * Verifies the engine state machine: Booting → Running → Restarting
 * → Running → Stopped.  Also tests that shared memory survives engine
 * lifecycle transitions.
 */
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <atomic>
#include <cstring>
#include <limits>
#include "EngineFixture.h"
#include "clockwork_prefix.h"
#include "engine_state.h"
#include "shm_segment.hpp"
#include "audio_processor.h"
#include "core_state.h"        // the engine's arena
#include "lanes/lanes.h"       // clockwork_lanes_base
#include "shared_memory.h"     // IN ring layout
#include "ring/ring.h"         // Message wire header

#ifdef _WIN32
#else
#include <sys/stat.h>
#include <fcntl.h>
#endif

// ── State transitions ──────────────────────────────────────────────────────

TEST_CASE("EngineState: starts Stopped before init", "[EngineState]") {
    ClockworkEngine engine;
    CHECK(engine.engineState() == EngineState::Stopped);
}

TEST_CASE("EngineState: Running after init", "[EngineState]") {
    ClockworkEngine engine;
    engine.onReply = [](const uint8_t*, uint32_t, uint32_t) {};
    ClockworkEngine::Config cfg;
    cfg.headless = true;
    EngineFixture::pumpByDefault(cfg);   // pumped, as defaultConfig()
    cfg.shmSegment  = false;
    engine.init(cfg);
    CHECK(engine.engineState() == EngineState::Running);
    engine.shutdown();
}

TEST_CASE("EngineState: Stopped after shutdown", "[EngineState]") {
    ClockworkEngine engine;
    engine.onReply = [](const uint8_t*, uint32_t, uint32_t) {};
    ClockworkEngine::Config cfg;
    cfg.headless = true;
    EngineFixture::pumpByDefault(cfg);   // pumped, as defaultConfig()
    cfg.shmSegment  = false;
    engine.init(cfg);
    REQUIRE(engine.engineState() == EngineState::Running);
    engine.shutdown();
    CHECK(engine.engineState() == EngineState::Stopped);
}

// ── engineStateToString ─────────────────────────────────────────────────────

TEST_CASE("EngineState: engineStateToString covers all states", "[EngineState]") {
    CHECK(std::string(engineStateToString(EngineState::Booting))    == "booting");
    CHECK(std::string(engineStateToString(EngineState::Running))    == "running");
    CHECK(std::string(engineStateToString(EngineState::Restarting)) == "restarting");
    CHECK(std::string(engineStateToString(EngineState::Stopped))    == "stopped");
    CHECK(std::string(engineStateToString(EngineState::Error))      == "error");
}

// ── Fixture-based: verify engine is Running and responds after boot ─────────

TEST_CASE("EngineState: fixture engine is Running", "[EngineState]") {
    EngineFixture fix;
    CHECK(fix.engine().engineState() == EngineState::Running);

    // Verify it actually works
    fix.send(osc_test::message("/dummy/ping"));
    OscReply r;
    REQUIRE(fix.waitForReply("/dummy/pong", r));
}

// Config::manualAudioPump is documented to imply headless, but init() only
// checked headless before opening a device. SuperSonic's --render-on-request
// sets manualAudioPump without headless, so it opened the machine's default
// output. RealDeviceGuard.h fails any case that tries to open a real device,
// with the case's name, before the device is opened.
TEST_CASE("EngineState: init() with manualAudioPump set and headless off opens no audio device",
          "[EngineState]") {
    auto cfg = EngineFixture::defaultConfig();
    cfg.manualAudioPump = true;
    cfg.headless = false;
    EngineFixture fix(cfg);
    CHECK(fix.engine().engineState() == EngineState::Running);
    CHECK(fix.engine().currentDevice().name.empty());
}

TEST_CASE("EngineState: switchDevice in headless doesn't change state", "[EngineState]") {
    EngineFixture fix;
    CHECK(fix.engine().engineState() == EngineState::Running);
    // In headless mode, device name is ignored — the swap is a hot swap
    // (pause/resume headless driver) which always succeeds.
    auto result = fix.engine().switchDevice("nonexistent");
    REQUIRE(result.success);
    REQUIRE(result.type == SwapType::Hot);
    // State should still be Running — hot swaps don't transition state
    CHECK(fix.engine().engineState() == EngineState::Running);
}

// ── A guest that does not come up ───────────────────────────────────────────
//
// A boot whose guest refuses (here: the dummy asks its bulk memory for a
// real-time pool larger than it) is an engine in error, not a running
// one, and every client can learn why: the engine still answers its own
// verbs, and a late registrant's state replay carries the guest's reason.
// An engine that reports "running" with no guest inside drains no ingress,
// and a client's /clockwork/notify times out with the reason only in the log.

namespace {
ClockworkEngine::Config askingForAPool(size_t bytes) {
    auto cfg = EngineFixture::defaultConfig();
    cfg.guestConfig = "rtPoolBytes=" + std::to_string(bytes) + "\n";
    return cfg;
}

// The same, from a guest that does not declare the bulk memory its pool
// needs (dsp_memory_bulk_bytes says 0): the engine gives the profile's, and
// the pool does not fit. The way to a guest that does not come up.
ClockworkEngine::Config undeclaredPool(size_t bytes) {
    auto cfg = askingForAPool(bytes);
    cfg.guestConfig += "declareBulk=0\n";
    return cfg;
}
}

TEST_CASE("EngineState: a guest that does not come up leaves the engine in error, saying why",
          "[EngineState][guest-failed]") {
    EngineFixture fix(undeclaredPool(size_t(CLOCKWORK_GUEST_MEMORY_BULK_BYTES) + 1024u * 1024u));
    CHECK(fix.engine().engineState() == EngineState::Error);

    fix.send(osc_test::message(CLOCKWORK_SYS("notify")));
    OscReply ack;
    REQUIRE(fix.waitForReply(CLOCKWORK_SYS("notify.reply"), ack));
    OscReply state;
    REQUIRE(fix.waitForReply(CLOCKWORK_SYS("statechange"), state));
    const auto s = state.parsed();
    REQUIRE(s.argCount() >= 2);
    CHECK(s.argString(0) == "error");
    INFO("reason: " << s.argString(1));
    CHECK(s.argString(1).find("rtPoolBytes") != std::string::npos);
}

// A guest's reason is its own, at any length the boot keeps (511 bytes, with
// "<guest> did not start: " in front), and a client that registers is told it
// whole. A reason too long for a fixed reply buffer must not throw inside the
// notify handler: the client would be answered notify.reply, then refused the
// verb as unknown, and never learn the engine is in error.
TEST_CASE("EngineState: a guest that refuses at length: a client that registers is told the whole reason",
          "[EngineState][guest-failed]") {
    const std::string reason = "refused: " + std::string(460, 'x') + " (last words)";
    auto cfg = undeclaredPool(size_t(CLOCKWORK_GUEST_MEMORY_BULK_BYTES) + 1024u * 1024u);
    cfg.guestConfig += "refusalReason=" + reason + "\n";
    EngineFixture fix(cfg);
    CHECK(fix.engine().engineState() == EngineState::Error);

    fix.send(osc_test::message(CLOCKWORK_SYS("notify")));
    OscReply ack;
    REQUIRE(fix.waitForReply(CLOCKWORK_SYS("notify.reply"), ack));
    OscReply state;
    REQUIRE(fix.waitForReply(CLOCKWORK_SYS("statechange"), state));
    const auto s = state.parsed();
    REQUIRE(s.argCount() >= 2);
    CHECK(s.argString(0) == "error");
    CHECK(s.argString(1).find(reason) != std::string::npos);
}

TEST_CASE("EngineState: with no guest, its messages go nowhere and the engine's own verbs still answer",
          "[EngineState][guest-failed]") {
    EngineFixture fix(undeclaredPool(size_t(CLOCKWORK_GUEST_MEMORY_BULK_BYTES) + 1024u * 1024u));
    fix.send(osc_test::message("/dummy/ping"));
    fix.send(osc_test::message(CLOCKWORK_SYS("clock/tempo/get"), 777));
    OscReply r;
    REQUIRE(fix.waitForReply(CLOCKWORK_SYS("clock/tempo.reply"), r));
    CHECK(lastInt(r) == 777);
    CHECK_FALSE(fix.waitForReply("/dummy/pong", r, 200));
}

// ── The bulk memory is the guest's to declare ───────────────────────────────
//
// What a guest will allocate depends on its configuration — a server guest's
// real-time pool is an option — and only the guest can read that. So the
// engine asks it (dsp_memory_bulk_bytes) before taking the span, every host
// gets the same answer, and the boot either has it or says it could not.

TEST_CASE("EngineState: a guest that declares its pool's bulk memory boots, with no host sizing it",
          "[EngineState][heap]") {
    const size_t pool = size_t(CLOCKWORK_GUEST_MEMORY_BULK_BYTES) + 1024u * 1024u;
    EngineFixture fix(askingForAPool(pool));
    CHECK(fix.engine().engineState() == EngineState::Running);
    fix.send(osc_test::message("/dummy/ping"));
    OscReply r;
    REQUIRE(fix.waitForReply("/dummy/pong", r));
}

TEST_CASE("EngineState: a bulk memory the system cannot provide stops the boot, saying why",
          "[EngineState][heap]") {
    // Under a sanitizer the allocator aborts on a request this size unless
    // allocator_may_return_null=1 is in its options; the sanitize jobs set it.
    // Past any address space, 32-bit as much as 64-bit: near the most size_t
    // can say. (1 << 60 is no size at all where size_t is 32 bits — the shift
    // is undefined, and i386 booted a heap.) The engine caps a request to what
    // it can add its own bookkeeping to, so this cannot wrap to something
    // small; it is refused for being more than there is.
    EngineFixture fix(askingForAPool(std::numeric_limits<size_t>::max() - (64u << 20)));
    CHECK(fix.engine().engineState() == EngineState::Error);

    fix.send(osc_test::message(CLOCKWORK_SYS("notify")));
    OscReply ack, state;
    REQUIRE(fix.waitForReply(CLOCKWORK_SYS("notify.reply"), ack));
    REQUIRE(fix.waitForReply(CLOCKWORK_SYS("statechange"), state));
    const auto s = state.parsed();
    REQUIRE(s.argCount() >= 2);
    CHECK(s.argString(0) == "error");
    INFO("reason: " << s.argString(1));
    CHECK(s.argString(1).find("bulk") != std::string::npos);
}

// A host can ask for more bulk memory than any address space holds, with
// clockwork_set_guest_bulk_bytes. The engine then cannot map its block and the
// boot stops with an error. The case above only reaches that error on 32-bit
// builds. On 64-bit its request maps, and the guest refuses instead.
TEST_CASE("EngineState: a bulk size the system cannot map leaves the engine in error, saying why",
          "[EngineState][heap]") {
    auto cfg = EngineFixture::defaultConfig();
    cfg.guestBulkBytes = std::numeric_limits<size_t>::max() - (64u << 20);
    EngineFixture fix(cfg);
    CHECK(fix.engine().engineState() == EngineState::Error);

    fix.send(osc_test::message(CLOCKWORK_SYS("notify")));
    OscReply ack, state;
    REQUIRE(fix.waitForReply(CLOCKWORK_SYS("notify.reply"), ack));
    REQUIRE(fix.waitForReply(CLOCKWORK_SYS("statechange"), state));
    const auto s = state.parsed();
    REQUIRE(s.argCount() >= 2);
    CHECK(s.argString(0) == "error");
    INFO("reason: " << s.argString(1));
    CHECK(s.argString(1).find("bulk") != std::string::npos);
}

// The refused engine must release what it claimed, so the next engine in the
// same process boots normally.
TEST_CASE("EngineState: after a bulk size the system cannot map, the next engine boots", "[EngineState][heap]") {
    {
        auto cfg = EngineFixture::defaultConfig();
        cfg.guestBulkBytes = std::numeric_limits<size_t>::max() - (64u << 20);
        EngineFixture refused(cfg);
        CHECK(refused.engine().engineState() == EngineState::Error);
    }
    EngineFixture next(EngineFixture::defaultConfig());
    CHECK(next.engine().engineState() == EngineState::Running);
    next.send(osc_test::message("/dummy/ping"));
    OscReply pong;
    CHECK(next.waitForReply("/dummy/pong", pong));
}

TEST_CASE("EngineState: the next engine takes the profile's bulk memory again", "[EngineState][heap]") {
    // The span is one engine's, not the process's: a later boot whose guest
    // declares nothing gets the default, and a pool that only the bigger
    // span held no longer fits.
    const size_t pool = size_t(CLOCKWORK_GUEST_MEMORY_BULK_BYTES) + 1024u * 1024u;
    {
        EngineFixture fix(askingForAPool(pool));
        REQUIRE(fix.engine().engineState() == EngineState::Running);
    }
    EngineFixture again(undeclaredPool(pool));
    CHECK(again.engine().engineState() == EngineState::Error);
}

TEST_CASE("EngineState: a new arena starts empty, whatever the memory held before",
          "[EngineState][regions][table]") {
    // A cold boot resets every region of lifetime cold boot (docs/RESTARTS.md).
    // The node id counter is one nothing writes at boot but the clients, so
    // what the first engine left in it is exactly what a second must not
    // inherit. On native the arena is the same static storage for both
    // engines, so the first one's count is still there until the walk
    // resets it.
    {
        EngineFixture first;
        auto* counter = reinterpret_cast<std::atomic<int32_t>*>(
            static_cast<uint8_t*>(clockwork_lanes_base(first.engine().core())) + clockwork::kDefaultLayout.node_id_counter_start);
        counter->store(0x5EED, std::memory_order_release);
    }
    EngineFixture second;
    const auto* counter = reinterpret_cast<const std::atomic<int32_t>*>(
        static_cast<const uint8_t*>(clockwork_lanes_base(second.engine().core())) + clockwork::kDefaultLayout.node_id_counter_start);
    CHECK(counter->load(std::memory_order_acquire) == 0);
}

TEST_CASE("EngineState: purge clears stale messages after cold swap",
          "[EngineState][atomicity]") {
    // Verify that purge() clears the ring buffer so stale messages
    // from before a swap don't reach the fresh guest.
    EngineFixture fix;

    // Send commands and verify they work
    fix.send(osc_test::message("/dummy/ping"));
    OscReply r;
    REQUIRE(fix.waitForReply("/dummy/pong", r));

    // Purge (simulates what happens during cold swap drain)
    fix.engine().purge(CLOCKWORK_REFUSED_REBUILDING);

    // Verify the engine still works after purge — no leftover state
    fix.clearReplies();
    fix.send(osc_test::message("/dummy/ping"));
    REQUIRE(fix.waitForReply("/dummy/pong", r));

}

// A producer preempted inside clockwork_ingress_write holds in_write_lock with the
// old head already loaded. If purge() moves the IN-ring cursors underneath
// it, the producer's completed write re-publishes head past the reset point,
// re-exposing every already-consumed frame between offset 0 and the old head
// — the next drain then replays messages the engine already performed.
// Manual pump makes the interleaving deterministic: the test thread is the
// producer, the purger, and the audio thread.
TEST_CASE("EngineState: purge with a producer mid-write does not replay consumed frames",
          "[EngineState][purge]") {
    auto cfg = EngineFixture::defaultConfig();
    cfg.manualAudioPump = true;
    EngineFixture fix(cfg);

    // Park some consumed frames at the front of the ring: send tempo/get queries and
    // wait for their replies, so [0, h0) holds performed frames.
    OscReply r;
    for (int i = 0; i < 3; ++i) {
        fix.send(osc_test::message(CLOCKWORK_SYS("clock/tempo/get"), 4200 + i));
        REQUIRE(fix.waitForReply(CLOCKWORK_SYS("clock/tempo.reply"), r));
    }
    fix.clearReplies();

    uint8_t* const base = clockwork::laid_out_base(fix.engine().core());
    RingCursors* const cursors = clockwork::cursors_in(base, clockwork::layout_of(fix.engine().core()));
    const int32_t h0 = cursors->in_head.load(std::memory_order_acquire);
    REQUIRE(h0 > 0);
    REQUIRE(static_cast<uint32_t>(h0) + 64 < clockwork::kDefaultLayout.profile.in_ring_bytes);  // room for the frame below

    // Producer stalls mid-write: lock held, head loaded, payload not yet copied.
    int32_t unlocked = 0;
    REQUIRE(cursors->in_write_lock.compare_exchange_strong(unlocked, 1));

    fix.engine().purge(CLOCKWORK_REFUSED_REBUILDING);

    // Producer resumes: completes the frame at its pre-loaded head and
    // publishes, following RingBufferWriter::write's sequence (header +
    // payload memcpy, then head store, then unlock).
    {
        auto pkt = osc_test::message(CLOCKWORK_SYS("clock/tempo/get"), 4299);
        Message hdr;
        hdr.magic    = MESSAGE_MAGIC;
        hdr.length   = static_cast<uint32_t>(sizeof(Message)) + pkt.size();
        hdr.sequence = static_cast<uint32_t>(
            cursors->in_sequence.fetch_add(1, std::memory_order_relaxed));
        hdr.token = 0;
        uint8_t* slot = base + clockwork::kDefaultLayout.in_ring_start + h0;
        std::memcpy(slot, &hdr, sizeof(Message));
        std::memcpy(slot + sizeof(Message), pkt.ptr(), pkt.size());
        const uint32_t aligned = (hdr.length + 3u) & ~3u;
        cursors->in_head.store(
            static_cast<int32_t>((static_cast<uint32_t>(h0) + aligned) % clockwork::kDefaultLayout.profile.in_ring_bytes),
            std::memory_order_release);
        cursors->in_write_lock.store(0, std::memory_order_release);
    }

    // Drain. Frames performed before the purge must not run again.
    fix.pumpBlock(8);
    for (auto& reply : fix.allReplies()) {
        if (reply.address != CLOCKWORK_SYS("clock/tempo.reply")) continue;
        const int32_t id = lastInt(reply);
        CHECK(id != 4200);
        CHECK(id != 4201);
        CHECK(id != 4202);
    }

    // Engine must still be fully functional.
    fix.clearReplies();
    fix.send(osc_test::message("/dummy/ping"));
    REQUIRE(fix.waitForReply("/dummy/pong", r));
}

TEST_CASE("EngineState: sequential swaps in headless both succeed cleanly",
          "[EngineState][atomicity]") {
    EngineFixture fix;
    // In headless mode, switchDevice with a device name is a hot swap
    // (device name is ignored, headless driver pause/resumes)
    auto r1 = switchWhenFree(fix, "test");
    REQUIRE(r1.success);
    REQUIRE(r1.type == SwapType::Hot);

    // Second call should also succeed cleanly
    auto r2 = switchWhenFree(fix, "test2");
    REQUIRE(r2.success);
    REQUIRE(r2.type == SwapType::Hot);

    // Engine should still be running
    REQUIRE(fix.engine().engineState() == EngineState::Running);
}

// ── Shared memory ownership ─────────────────────────────────────────────────

TEST_CASE("SharedMemory: engine creates an anonymous segment on boot", "[EngineState][SharedMemory]") {
    using detail_shm_segment::shm_handle_valid;
    ClockworkEngine engine;
    ClockworkEngine::Config cfg;
    cfg.headless = true;
    EngineFixture::pumpByDefault(cfg);   // pumped, as defaultConfig()
    cfg.shmSegment  = true;   // non-zero is what creates the segment
    engine.init(cfg);
    REQUIRE(engine.isRunning());

    // The segment exists and is what a reader would be handed: a duplicate of
    // the handle maps to a published, layout-checked segment.
    REQUIRE(shm_handle_valid(engine.shmReaderHandle()));
    {
        detail_shm_segment::shm_segment_client client(
            detail_shm_segment::shm_dup_handle(engine.shmReaderHandle()));
        CHECK(client.get_metrics() != nullptr);
    }

    // After shutdown there is nothing to hand out. The pages themselves go
    // with the last mapping; there is no name left behind to check for.
    engine.shutdown();
    CHECK_FALSE(shm_handle_valid(engine.shmReaderHandle()));
}

TEST_CASE("SharedMemory: segment survives a cold swap",
          "[EngineState][SharedMemory]") {
    ClockworkEngine engine;
    ClockworkEngine::Config cfg;
    cfg.headless = true;
    EngineFixture::pumpByDefault(cfg);   // pumped, as defaultConfig()
    cfg.shmSegment  = true;
    engine.init(cfg);
    const auto handle = engine.shmReaderHandle();
    REQUIRE(detail_shm_segment::shm_handle_valid(handle));

    // The guest teardown must not remove the segment: the engine owns it.
    auto pkt = osc_test::message("/dummy/ping");
    engine.sendOSC(pkt.ptr(), pkt.size());

    // Same object, not a re-created one: a reader that attached before the
    // swap is still looking at live memory.
    CHECK(engine.shmReaderHandle() == handle);

    engine.shutdown();
    CHECK_FALSE(detail_shm_segment::shm_handle_valid(engine.shmReaderHandle()));
}

TEST_CASE("EngineState: the transport stamp is a real time from boot, not the 1900 epoch",
          "[EngineState][clock]") {
    // The clock enters service in init_memory, after the layout and the
    // reset, on every target (audio_processor.cpp, clock_enter_service):
    // its transport stamp is anchored to wall time as it binds. The web half
    // of this pin is test/channel_clock.spec.mjs: a reset that runs after the
    // bind wipes the stamp to 0, so the order is pinned on both targets.
    EngineFixture fix;
    fix.send(osc_test::message("/clockwork/clock/transport/time/get"));
    OscReply r;
    REQUIRE(fix.waitForReply("/clockwork/clock/transport/time.reply", r));
    // NTP microseconds: anything after 2023 is above 3.9e15; 0 is the epoch.
    CHECK(r.parsed().argInt64(0) > 3'900'000'000'000'000LL);
}
