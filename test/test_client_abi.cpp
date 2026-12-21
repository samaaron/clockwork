// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_client_abi.cpp — the client boundary, and the claim that it is the only
 * door.
 *
 * src/clockwork_client.h says a remote peer's traffic and an embedder's client
 * meet the same code. That is worth asserting rather than believing: the whole
 * value of the boundary is that there is one implementation of the ring
 * arithmetic, and a second path reintroduced quietly would look exactly like
 * this file still passing.
 *
 * So the cases below drive an engine through the ABI and through ingest() —
 * which is what a UDP datagram reaches — and require both to arrive.
 */
#include "EngineFixture.h"
#include "clockwork_client.h"
#include "params/clockwork_params.h"
#include "ring/ring.h"           // Message: the ring frame's header
#include "lanes/lanes.h"
#include "shared_memory.h"
#include "shm_tap_stream.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

// The engine's arena, as audio_processor.cpp publishes it: the same base an
// in-process client addresses.
namespace {
// The engine's arena (clockwork_lanes_base).
uint8_t* arenaBase(const engine_test::Engine& e) { return static_cast<uint8_t*>(clockwork_lanes_base(e.engine.core())); }

// The offset of the first byte in [from, to) at which `a` and `b` differ, or -1 when they are the same there.
int64_t firstDifference(const uint8_t* a, const uint8_t* b, uint32_t from, uint32_t to) {
    for (uint32_t at = from; at < to; ++at)
        if (a[at] != b[at]) return at;
    return -1;
}
}

#include <algorithm>
#include <atomic>
#include <mutex>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using engine_test::Engine;

namespace {

// A handle onto the engine this process is running, which is what a plugin's
// GUI has and what a WebAssembly build has: same address space, no segment.
ClockworkClient* openInProcess(const Engine& e, ClockworkStatus* st) {
    return clockwork_client_open_memory(arenaBase(e), clockwork::kDefaultLayout.arena_bytes, st);
}

// An OSC message of exactly `total` bytes (a multiple of 4, at least 12): "/x", a blob filling the rest.
osc_test::Packet messageOfBytes(uint32_t total) {
    const std::vector<uint8_t> blob(total - 12, 0);   // "/x\0\0" ",b\0\0" and the blob's size word are 12 bytes
    auto p = osc_test::messageWithBlob("/x", blob.data(), blob.size());
    REQUIRE(p.size() == total);
    return p;
}

} // namespace

// Frames never wrap round the end of the ring. With the ring empty and its write position halfway round, a frame
// longer than half the ring fits neither before the end nor at the front, so it would be refused as full forever,
// and the caller is told to retry. Such a message is refused as too big instead, at once. Half the ring, header
// included, always fits an empty ring, wherever its write position is.
TEST_CASE("client abi: a message longer than half the ring is refused as too big, not as full forever",
          "[client][abi]") {
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);
    const uint32_t ring = clockwork::kDefaultLayout.profile.in_ring_bytes;
    const uint32_t header = sizeof(Message);
    RingCursors* const cursors = clockwork::cursors_in(arenaBase(e), clockwork::kDefaultLayout);

    // Half the ring, header and all, from the start; once the engine has read it the ring is empty and the write
    // position is halfway round.
    const auto half = messageOfBytes(ring / 2 - header);
    REQUIRE(cursors->in_head.load() == 0);
    REQUIRE(clockwork_client_send(c, half.ptr(), half.size(), 0) == CLOCKWORK_OK);
    for (int i = 0; i < 4 && cursors->in_tail.load() != cursors->in_head.load(); ++i) e.engine.pumpAudioBlock();
    REQUIRE(cursors->in_tail.load() == cursors->in_head.load());
    REQUIRE(cursors->in_head.load() == static_cast<int32_t>(ring / 2));

    // Four bytes more than half could never go in here, empty as the ring is. Half still does.
    const auto over = messageOfBytes(ring / 2 - header + 4);
    CHECK(clockwork_client_send(c, over.ptr(), over.size(), 0) == CLOCKWORK_E_TOO_BIG);
    CHECK(clockwork_client_send(c, half.ptr(), half.size(), 0) == CLOCKWORK_OK);
    for (int i = 0; i < 4 && cursors->in_tail.load() != cursors->in_head.load(); ++i) e.engine.pumpAudioBlock();

    clockwork_client_close(c);
}

// A client sending a lot at once (a folder of definitions, say) sizes its bursts by the ring it sends into, and
// keeps each message under the largest that ring always takes. The info says both, and the send door agrees.
TEST_CASE("client abi: info says how much the send ring holds and the largest message it always takes",
          "[client][abi]") {
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);

    ClockworkClientInfo info{};
    info.struct_bytes = sizeof(info);
    REQUIRE(clockwork_client_info(c, &info) == CLOCKWORK_OK);
    const uint32_t ring = clockwork::kDefaultLayout.profile.in_ring_bytes;
    CHECK(info.send_ring_bytes == ring);
    CHECK(info.max_message_bytes == ring / 2 - sizeof(Message));

    const auto largest = messageOfBytes(info.max_message_bytes);
    CHECK(clockwork_client_send(c, largest.ptr(), largest.size(), 0) == CLOCKWORK_OK);
    const auto over = messageOfBytes(info.max_message_bytes + 4);
    CHECK(clockwork_client_send(c, over.ptr(), over.size(), 0) == CLOCKWORK_E_TOO_BIG);
    for (int i = 0; i < 4; ++i) e.engine.pumpAudioBlock();

    clockwork_client_close(c);
}

TEST_CASE("client abi: a message sent through the boundary reaches the guest",
          "[client][abi]") {
    Engine e;

    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);
    REQUIRE(c != nullptr);

    // Ordinary traffic, from a client that is not the engine.
    const auto ping = osc_test::message("/dummy/ping");
    CHECK(clockwork_client_send(c, ping.ptr(), ping.size(), 0xC11E) == CLOCKWORK_OK);

    osc_test::ParsedReply r;
    REQUIRE(e.reply("/dummy/pong", r));

    clockwork_client_close(c);
}

TEST_CASE("client abi: the engine's own ingest goes through the same door",
          "[client][abi]") {
    // THE POINT OF THE BOUNDARY. ClockworkEngine::ingest is what a UDP
    // datagram reaches after the transport has minted an token for its
    // sender, and it calls clockwork_client_send rather than writing the ring
    // itself. A client's message and a remote peer's therefore travel the same
    // code, and this asserts they land alike.
    Engine e;

    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);

    const auto viaAbi = osc_test::message("/dummy/ping");
    CHECK(clockwork_client_send(c, viaAbi.ptr(), viaAbi.size(), 0xAAAA) == CLOCKWORK_OK);
    osc_test::ParsedReply r1;
    REQUIRE(e.reply("/dummy/pong", r1));

    // The transport's route, with a different token so the two are told apart.
    const auto viaIngest = osc_test::message("/dummy/ping");
    e.engine.ingest(viaIngest.ptr(), viaIngest.size(), 0xBBBB);
    osc_test::ParsedReply r2;
    REQUIRE(e.reply("/dummy/pong", r2));

    clockwork_client_close(c);
}

// And it says what the door said: an embedder that hands it a packet learns
// whether the packet went in, and why not — CLOCKWORK_E_TOO_BIG is a verdict
// (the ring can never hold it), CLOCKWORK_E_FULL a moment.
TEST_CASE("client abi: the engine's ingest returns what the door said, and counts a refusal as dropped",
          "[client][abi]") {
    Engine e;
    const auto ping = osc_test::message("/dummy/ping");
    CHECK(e.engine.ingest(ping.ptr(), ping.size(), 0xCCCC) == CLOCKWORK_OK);
    osc_test::ParsedReply r;
    REQUIRE(e.reply("/dummy/pong", r));

    const uint32_t droppedBefore = e.engine.getMetrics().messages_dropped.load();
    std::vector<uint8_t> huge(8u * 1024u * 1024u, 0);
    std::memcpy(huge.data(), "/big\0\0\0\0,\0\0\0", 12);
    CHECK(e.engine.ingest(huge.data(), static_cast<uint32_t>(huge.size()), 0xCCCC) == CLOCKWORK_E_TOO_BIG);
    CHECK(e.engine.getMetrics().messages_dropped.load() == droppedBefore + 1);
}

TEST_CASE("client abi: a message built in the ring arrives like any other",
          "[client][abi][reserve]") {
    // A caller whose bytes do not exist yet reserves room and builds the frame
    // where it will live. The engine cannot tell the difference, which is the
    // whole point: this is the same door, entered without a buffer.
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);

    const auto ping = osc_test::message("/dummy/ping");

    uint8_t* room = clockwork_client_send_begin(c, ping.size(), &st);
    REQUIRE(st == CLOCKWORK_OK);
    REQUIRE(room != nullptr);
    std::memcpy(room, ping.ptr(), ping.size());
    REQUIRE(clockwork_client_send_commit(c, ping.size(), 0xD00D) == CLOCKWORK_OK);

    osc_test::ParsedReply r;
    REQUIRE(e.reply("/dummy/pong", r));

    clockwork_client_close(c);
}

TEST_CASE("client abi: the ring advances by what was used, not what was asked for",
          "[client][abi][reserve]") {
    // THE PROPERTY THAT MAKES A GENEROUS BOUND FREE. An encoder knows an upper
    // bound before it knows a length, so it reserves the bound; if the ring
    // charged for the bound, a client that guessed high would fill it in a
    // handful of messages.
    //
    // Reserving 64 KiB and committing a few dozen bytes, far more times than
    // the ring could hold at 64 KiB apiece, is the assertion.
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);

    // The ring is filled with an address the guest has no verb for: taken off
    // the ring and not answered. A ping apiece had the guest answer thousands
    // of pongs into an egress ring a sixth the size, with no client reading
    // them, and most were refused (checkNoEgressLost) — a flood of replies
    // is not what this case is about. The same length as a ping.
    const auto unanswered = osc_test::message("/dummy/none");
    const uint32_t bound = 64 * 1024;
    const uint32_t rounds = (clockwork::kDefaultLayout.profile.in_ring_bytes / bound) * 4;
    REQUIRE(rounds > 4);

    // NOTHING IS DRAINED WHILE THIS RUNS, which is what makes it an
    // assertion. Pumping between sends would free space either way and the
    // count would come out the same whether the ring charged for the bound or
    // for the message.
    uint32_t sent = 0;
    while (true) {
        uint8_t* room = clockwork_client_send_begin(c, bound, &st);
        if (room == nullptr) break;
        std::memcpy(room, unanswered.ptr(), unanswered.size());
        REQUIRE(clockwork_client_send_commit(c, unanswered.size(), 1) == CLOCKWORK_OK);
        ++sent;
        if (sent > 100000) break;   // a runaway is a failure, not a hang
    }

    // Charging the bound would fit a dozen; charging the message fits
    // thousands. The gap is wide enough that no tuning sits between them.
    CHECK(sent > rounds * 20);

    // Drained, the ring takes a message again, and the guest answers it.
    e.pump(0.5);
    const auto ping = osc_test::message("/dummy/ping");
    REQUIRE(clockwork_client_send(c, ping.ptr(), ping.size(), 1) == CLOCKWORK_OK);
    osc_test::ParsedReply r;
    REQUIRE(e.reply("/dummy/pong", r));

    clockwork_client_close(c);
}

TEST_CASE("client abi: a reservation given back leaves the ring working",
          "[client][abi][reserve]") {
    // Abandoning a reservation is the one way to stop this ring for good, so
    // the two ways of ending one are worth pinning: abort publishes nothing
    // and releases, and a bad length does the same rather than holding on.
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);

    const auto ping = osc_test::message("/dummy/ping");

    // Abort.
    REQUIRE(clockwork_client_send_begin(c, 128, &st) != nullptr);
    clockwork_client_send_abort(c);

    // Committing more than was reserved: refused, and NOT still holding the
    // lock — the send below would hang for ever if it were.
    uint8_t* room = clockwork_client_send_begin(c, 16, &st);
    REQUIRE(room != nullptr);
    CHECK(clockwork_client_send_commit(c, 4096, 0) == CLOCKWORK_E_ARG);

    // Commit with nothing open is an argument fault, not a crash.
    CHECK(clockwork_client_send_commit(c, 4, 0) == CLOCKWORK_E_ARG);
    // And abort with nothing open is simply accepted.
    clockwork_client_send_abort(c);

    // The ring still works, which is what all of the above was protecting.
    CHECK(clockwork_client_send(c, ping.ptr(), ping.size(), 7) == CLOCKWORK_OK);
    osc_test::ParsedReply r;
    REQUIRE(e.reply("/dummy/pong", r));

    clockwork_client_close(c);
}

TEST_CASE("client abi: a second reservation is refused rather than deadlocked",
          "[client][abi][reserve]") {
    // Beginning twice would take a lock this thread already holds. That is a
    // hang, not an error, so it is refused before the lock is touched.
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);

    REQUIRE(clockwork_client_send_begin(c, 64, &st) != nullptr);

    ClockworkStatus second = CLOCKWORK_OK;
    CHECK(clockwork_client_send_begin(c, 64, &second) == nullptr);
    CHECK(second == CLOCKWORK_E_ARG);

    clockwork_client_send_abort(c);

    // Bad arguments, and a bound the ring can never satisfy, both refuse
    // without taking the lock — proven by the working send afterwards.
    CHECK(clockwork_client_send_begin(c, 0, &second) == nullptr);
    CHECK(second == CLOCKWORK_E_ARG);
    CHECK(clockwork_client_send_begin(c, clockwork::kDefaultLayout.profile.in_ring_bytes + 1024, &second) == nullptr);
    CHECK(second == CLOCKWORK_E_TOO_BIG);

    const auto ping = osc_test::message("/dummy/ping");
    CHECK(clockwork_client_send(c, ping.ptr(), ping.size(), 3) == CLOCKWORK_OK);

    clockwork_client_close(c);
}

TEST_CASE("client abi: refusals are told apart", "[client][abi]") {
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);

    const auto ping = osc_test::message("/dummy/ping");

    // Bad arguments are not backpressure and must not read as it: a caller
    // that retries on E_FULL would spin forever on a null pointer.
    CHECK(clockwork_client_send(c, nullptr, 4, 0) == CLOCKWORK_E_ARG);
    CHECK(clockwork_client_send(c, ping.ptr(), 0, 0) == CLOCKWORK_E_ARG);

    // Too big is a verdict, not a moment. A frame larger than the ring will
    // never fit however long a caller waits, so it is refused differently from
    // a ring that happens to be full.
    std::vector<uint8_t> huge(clockwork::kDefaultLayout.profile.in_ring_bytes + 1024, 0);
    CHECK(clockwork_client_send(c, huge.data(),
                                static_cast<uint32_t>(huge.size()), 0) == CLOCKWORK_E_TOO_BIG);

    clockwork_client_close(c);
}

TEST_CASE("client abi: between instances a message for the guest is refused at the boundary, and clockwork's own goes through",
          "[client][abi][ColdSwap]") {
    // The flag is in the cursors region, so this is what every writer sees —
    // a client in this process, a peer on a segment, the browser's ring
    // writer — and the boundary is where each of them is told
    // (docs/RESTARTS.md).
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);

    const auto ping = osc_test::message("/dummy/ping");
    const auto sys  = osc_test::message(CLOCKWORK_SYS("ping"));
    ClockworkStatus guestStatus = CLOCKWORK_OK, sysStatus = CLOCKWORK_E_ARG;
    e.engine.testRebuildFailure = [&]() -> std::string {
        guestStatus = clockwork_client_send(c, ping.ptr(), ping.size(), 0xC11E);
        sysStatus   = clockwork_client_send(c, sys.ptr(), sys.size(), 0xC11E);
        return "";
    };
    const auto r = e.engine.switchDevice("", 44100);
    e.engine.testRebuildFailure = nullptr;
    REQUIRE(r.success);

    CHECK(guestStatus == CLOCKWORK_E_NO_INSTANCE);
    CHECK(sysStatus == CLOCKWORK_OK);
    CHECK(std::string(clockwork_client_status_text(CLOCKWORK_E_NO_INSTANCE)).find("no instance") == 0);

    // With an instance again, the same message goes through.
    CHECK(clockwork_client_send(c, ping.ptr(), ping.size(), 0xC11E) == CLOCKWORK_OK);
    osc_test::ParsedReply pong;
    CHECK(e.reply("/dummy/pong", pong));

    clockwork_client_close(c);
}

TEST_CASE("client abi: a control verb of clockwork's is written to the control ring, not the in ring",
          "[client][abi][control-ring]") {
    // The engine serves the control ring (its control pass drains it), and
    // says so in the cursors region, so a client in any process writes a
    // control verb where no audio block is between it and its answer. The
    // verbs the audio thread performs, and the guest's, ride the in ring.
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);
    REQUIRE(clockwork_control_served(e.engine.core()));

    const auto* cursors = reinterpret_cast<const RingCursors*>(arenaBase(e) + clockwork::kDefaultLayout.ring_cursors_start);
    const auto* control = reinterpret_cast<const ControlRingCursors*>(arenaBase(e) + clockwork::kDefaultLayout.control_ring_start);
    const auto notify = osc_test::message(CLOCKWORK_SYS("notify"));
    const auto ping   = osc_test::message(CLOCKWORK_SYS("ping"));
    const auto guest  = osc_test::message("/dummy/ping");

    // The control pass may drain the control ring at any moment, so what is
    // pinned is which ring each write moved: the in ring's head, and the
    // control ring's sequence, which only a write advances.
    const int32_t in0 = cursors->in_head.load(std::memory_order_acquire);
    const int32_t ctlSeq0 = control->sequence.load(std::memory_order_acquire);
    CHECK(clockwork_client_send(c, notify.ptr(), notify.size(), 0xC11E) == CLOCKWORK_OK);
    CHECK(cursors->in_head.load(std::memory_order_acquire) == in0);
    CHECK(control->sequence.load(std::memory_order_acquire) != ctlSeq0);
    const int32_t ctlSeq1 = control->sequence.load(std::memory_order_acquire);
    CHECK(clockwork_client_send(c, ping.ptr(), ping.size(), 0xC11E) == CLOCKWORK_OK);
    CHECK(clockwork_client_send(c, guest.ptr(), guest.size(), 0xC11E) == CLOCKWORK_OK);
    CHECK(cursors->in_head.load(std::memory_order_acquire) != in0);
    CHECK(control->sequence.load(std::memory_order_acquire) == ctlSeq1);

    // And the engine answered the control verb: the registration's reply.
    osc_test::ParsedReply ack;
    CHECK(e.reply(CLOCKWORK_SYS("notify.reply"), ack));
    clockwork_client_close(c);
}

TEST_CASE("client abi: regions are named, and absent is an answer",
          "[client][abi]") {
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkRegion reg{};
    {
        Engine e;
        ClockworkClient* c = openInProcess(e, &st);
        REQUIRE(st == CLOCKWORK_OK);

        REQUIRE(clockwork_client_region(c, CLOCKWORK_REGION_METRICS, &reg) == CLOCKWORK_OK);
        CHECK(reg.base == arenaBase(e) + METRICS_START);
        CHECK(reg.bytes == METRICS_SIZE);
        CHECK(reg.writable == 0);          // the engine's to write, not ours

        REQUIRE(clockwork_client_region(c, CLOCKWORK_REGION_WINDOW, &reg) == CLOCKWORK_OK);
        CHECK(reg.bytes == clockwork::kDefaultLayout.profile.window_bytes);

        // The device layer's account of its callback, beside the metrics: the
        // same flat-uint32 shape, the region the schema's nativeStats table
        // indexes, and nothing a client may write.
        REQUIRE(clockwork_client_region(c, CLOCKWORK_REGION_NATIVE_STATS, &reg) == CLOCKWORK_OK);
        CHECK(reg.base == arenaBase(e) + NATIVE_STATS_START);
        CHECK(reg.bytes == NATIVE_STATS_SIZE);
        CHECK(reg.writable == 0);

        // The lanes, where the engine carved them in this process (the case
        // below holds them). A region this engine does not expose says so rather
        // than handing back a pointer into whatever is next along: an engine
        // booted with no lanes has none to name.
        REQUIRE(clockwork_client_region(c, CLOCKWORK_REGION_ASSETS, &reg) == CLOCKWORK_OK);
        // This engine's assets area is one size from boot, so it cannot be made larger.
        const uint32_t assetsBytes = reg.bytes;
        CHECK(clockwork_client_grow_assets(c, 65536) == CLOCKWORK_E_TOO_BIG);
        CHECK(clockwork_client_grow_assets(c, 0) == CLOCKWORK_OK);
        CHECK(clockwork_client_grow_assets(nullptr, 65536) == CLOCKWORK_E_ARG);
        REQUIRE(clockwork_client_region(c, CLOCKWORK_REGION_ASSETS, &reg) == CLOCKWORK_OK);
        CHECK(reg.bytes == assetsBytes);
        clockwork_client_close(c);
    }

    // One engine at a time in a process (clockwork_core.h): the first is gone.
    Engine bare([](ClockworkEngine::Config& cfg) { cfg.assetsBytes = 0; cfg.returnsBytes = 0; });
    ClockworkClient* c = openInProcess(bare, &st);
    REQUIRE(st == CLOCKWORK_OK);
    CHECK(clockwork_client_region(c, CLOCKWORK_REGION_ASSETS, &reg) == CLOCKWORK_E_ABSENT);
    CHECK(clockwork_client_grow_assets(c, 65536) == CLOCKWORK_E_ABSENT);
    CHECK(clockwork_client_region(c, CLOCKWORK_REGION_RETURNS, &reg) == CLOCKWORK_E_ABSENT);
    clockwork_client_close(c);
}

TEST_CASE("client abi: an older caller's struct is not written past",
          "[client][abi]") {
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);

    // A caller built against a smaller version of the struct sets its own
    // size. The library must fill that much and no more — this is the whole
    // mechanism that lets the two sides be different ages, so it is asserted
    // by watching a guard byte past the end.
    struct { ClockworkClientInfo info; uint32_t guard; } probe{};
    probe.guard = 0xFEEDFACEu;
    probe.info.struct_bytes = sizeof(uint32_t) * 4;   // pretend to be an old build

    REQUIRE(clockwork_client_info(c, &probe.info) == CLOCKWORK_OK);
    CHECK(probe.guard == 0xFEEDFACEu);
    CHECK(probe.info.abi_version == CLOCKWORK_CLIENT_ABI_VERSION);
    // Beyond the declared size nothing was written, so the tail is still zero.
    CHECK(probe.info.sample_rate == 0.0);

    // A caller of this build's size gets the geometry: what the engine was
    // initialised with, which is what a client sizes its buffers by.
    ClockworkClientInfo full{};
    full.struct_bytes = sizeof(full);
    REQUIRE(clockwork_client_info(c, &full) == CLOCKWORK_OK);
    CHECK(full.sample_rate == Catch::Approx(clockwork_sample_rate(e.engine.core())));
    CHECK(full.block_frames == clockwork_block_size(e.engine.core()));
    CHECK(full.output_channels > 0);
    CHECK(full.features & CLOCKWORK_FEATURE_TAPS);

    clockwork_client_close(c);
}

TEST_CASE("client abi: a tap slot reads as silence unless it is live", "[client][abi]") {
    // A slot that was never claimed, or was released, still holds whatever
    // its ring last carried. The header promises a reader silence for it —
    // `out` always fully written — so a display never draws a dead slot's
    // last window as if it were sounding now.
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);

    ClockworkAudioTapReader r{};
    r.struct_bytes = sizeof(r);
    REQUIRE(clockwork_client_audio_tap_open(c, 0, &r) == CLOCKWORK_OK);
    CHECK(clockwork_client_audio_tap_valid(&r) == 0);

    const uint32_t frames = 64;
    std::vector<float> out(frames * TAP_STREAM_CHANNELS, 7.0f);
    uint32_t channels = 0;
    CHECK(clockwork_client_audio_tap_read(c, &r, UINT64_MAX, frames, out.data(), &channels) == 0);
    CHECK(channels == TAP_STREAM_CHANNELS);
    for (float s : out) REQUIRE(s == 0.0f);

    // The slot's producer claims it and writes a ramp: the reader sees the
    // ramp, right-aligned to the write edge.
    auto* slot = reinterpret_cast<shm_tap_stream*>(arenaBase(e) + clockwork::kDefaultLayout.taps_start + TAPS_HEADER_SIZE);
    shm_tap_stream_writer w(slot, clockwork::kDefaultLayout.profile.tap_ring_frames);
    w.activate(2);
    std::vector<float> l(256), rr(256);
    for (uint32_t i = 0; i < 256; ++i) { l[i] = static_cast<float>(i); rr[i] = -static_cast<float>(i); }
    const float* block[2] = { l.data(), rr.data() };
    w.write(block, 256, 0);
    CHECK(clockwork_client_audio_tap_valid(&r) == 1);
    std::fill(out.begin(), out.end(), 7.0f);
    REQUIRE(clockwork_client_audio_tap_read(c, &r, UINT64_MAX, frames, out.data(), &channels) == frames);
    CHECK(channels == 2);
    for (uint32_t f = 0; f < frames; ++f) {
        INFO("frame " << f);
        REQUIRE(out[f * 2] == static_cast<float>(192 + f));
        REQUIRE(out[f * 2 + 1] == -static_cast<float>(192 + f));
    }

    // Released: the ring still holds the ramp, and the reader reports none of it.
    slot->state.store(0, std::memory_order_release);
    CHECK(clockwork_client_audio_tap_valid(&r) == 0);
    std::fill(out.begin(), out.end(), 7.0f);
    CHECK(clockwork_client_audio_tap_read(c, &r, UINT64_MAX, frames, out.data(), &channels) == 0);
    for (float s : out) REQUIRE(s == 0.0f);

    clockwork_client_close(c);
}

TEST_CASE("client abi: a tap slot says how many times it went live", "[client][abi]") {
    // A client polls; a live spell can fall between two polls. The count
    // changes for every one, so a client that noted it can tell.
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);

    ClockworkAudioTapReader r{};
    r.struct_bytes = sizeof(r);
    REQUIRE(clockwork_client_audio_tap_open(c, 1, &r) == CLOCKWORK_OK);
    const uint32_t before = clockwork_client_audio_tap_activations(&r);

    auto* slot = reinterpret_cast<shm_tap_stream*>(arenaBase(e) + clockwork::kDefaultLayout.taps_start + TAPS_HEADER_SIZE
                                                      + clockwork::kDefaultLayout.tap_slot_bytes);
    shm_tap_stream_writer w(slot, clockwork::kDefaultLayout.profile.tap_ring_frames);
    w.activate(2);
    slot->state.store(0, std::memory_order_release);   // and gone again, unseen
    CHECK(clockwork_client_audio_tap_valid(&r) == 0);
    CHECK(clockwork_client_audio_tap_activations(&r) == before + 1);

    ClockworkAudioTapReader none{};
    CHECK(clockwork_client_audio_tap_activations(&none) == 0);
    CHECK(clockwork_client_audio_tap_activations(nullptr) == 0);

    clockwork_client_close(c);
}

TEST_CASE("client abi: a copy holds the parameter table when asked, whole or marked as being written", "[client][abi][copy][params]") {
    // For a panel with no view of the arena (docs/PARAMS.md): the table's bytes
    // as a reader in place has them, after the metrics and before the windows.
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);
    ClockworkRegion table{}, metrics{};
    REQUIRE(clockwork_client_region(c, CLOCKWORK_REGION_PARAMS, &table) == CLOCKWORK_OK);
    REQUIRE(clockwork_client_region(c, CLOCKWORK_REGION_METRICS, &metrics) == CLOCKWORK_OK);
    REQUIRE(table.bytes > sizeof(ClockworkParamsHeader));

    const ClockworkCopyWant want = { CLOCKWORK_COPY_TAP, 0, 8 };
    const uint32_t without = clockwork_client_copy_bytes(c, CLOCKWORK_COPY_METRICS, &want, 1);
    const uint32_t parts = CLOCKWORK_COPY_METRICS | CLOCKWORK_COPY_PARAMS;
    const uint32_t size = clockwork_client_copy_bytes(c, parts, &want, 1);
    REQUIRE(size == without + ((table.bytes + 7u) & ~7u));
    std::vector<uint8_t> out(size + 8, 0xAA);
    // What a copy takes is at most what copy_bytes said: a window with nothing to show holds no floats.
    const uint32_t n = clockwork_client_copy(c, parts, &want, 1, out.data(), size);
    REQUIRE(n > 0);
    REQUIRE(n <= size);
    CHECK(out[size] == 0xAA);

    ClockworkCopyHeader h{};
    std::memcpy(&h, out.data(), sizeof h);
    CHECK(h.bytes == n);
    REQUIRE(h.params_bytes == table.bytes);
    const size_t at = sizeof h + ((h.metrics_bytes + 7u) & ~7u);
    CHECK(std::memcmp(out.data() + at, table.base, table.bytes) == 0);
    CHECK(clockwork_params_header(out.data() + at) != nullptr);
    // The window follows it.
    ClockworkCopyWindow w{};
    std::memcpy(&w, out.data() + at + ((h.params_bytes + 7u) & ~7u), sizeof w);
    CHECK(w.source == CLOCKWORK_COPY_TAP);
    CHECK(w.slot == 0);

    // Not asked for, not there.
    std::fill(out.begin(), out.end(), uint8_t(0xAA));
    const uint32_t bare = clockwork_client_copy(c, CLOCKWORK_COPY_METRICS, &want, 1, out.data(), size);
    REQUIRE(bare > 0);
    CHECK(bare == n - ((table.bytes + 7u) & ~7u));
    std::memcpy(&h, out.data(), sizeof h);
    CHECK(h.params_bytes == 0);

    // A define under way while the copy is made: the copy says so, with the odd
    // generation a reader of the table waits on, and never passes for whole.
    auto* live = reinterpret_cast<ClockworkParamsHeader*>(static_cast<uint8_t*>(table.base));
    auto& word = *reinterpret_cast<std::atomic<uint32_t>*>(&live->generation);
    const uint32_t even = word.load();
    word.store(even + 1u);
    REQUIRE(clockwork_client_copy(c, parts, &want, 1, out.data(), size) == n);
    word.store(even);
    ClockworkParamsHeader copied{};
    std::memcpy(&copied, out.data() + at, sizeof copied);
    CHECK((copied.generation & 1u) == 1u);

    clockwork_client_close(c);
}

// The engine's metrics count the messages sent to it and their bytes (osc_out_messages_sent, osc_out_bytes_sent).
// clockwork_client_send and clockwork_client_send_commit keep the count, as clockwork_client_poll keeps the count of
// the replies it takes. So every host that sends through the client is counted, and none counts for itself: an
// embedder, the host of a sandboxed engine, a worklet, and ClockworkEngine::ingest, which sends through the client.
TEST_CASE("client abi: a message sent is counted in the engine's metrics once, and one the ring refuses is not", "[client][abi][metrics]") {
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);
    const PerformanceMetrics& m = e.engine.getMetrics();
    const auto messages = [&] { return m.osc_out_messages_sent.load(std::memory_order_relaxed); };
    const auto bytes = [&] { return m.osc_out_bytes_sent.load(std::memory_order_relaxed); };
    const uint32_t messagesBefore = messages(), bytesBefore = bytes();

    // To the in ring.
    const auto ping = osc_test::message("/dummy/ping");
    REQUIRE(clockwork_client_send(c, ping.ptr(), ping.size(), 0) == CLOCKWORK_OK);
    CHECK(messages() - messagesBefore == 1u);
    CHECK(bytes() - bytesBefore == ping.size());

    // To the in ring through a reservation.
    uint8_t* room = clockwork_client_send_begin(c, ping.size(), &st);
    REQUIRE(room != nullptr);
    std::memcpy(room, ping.ptr(), ping.size());
    REQUIRE(clockwork_client_send_commit(c, ping.size(), 0) == CLOCKWORK_OK);
    CHECK(messages() - messagesBefore == 2u);
    CHECK(bytes() - bytesBefore == 2u * ping.size());

    // One of clockwork's verbs, which goes to the control ring while the engine serves it.
    const auto sync = osc_test::message(CLOCKWORK_SYS("sync"), 7);
    REQUIRE(clockwork_client_send(c, sync.ptr(), sync.size(), 0) == CLOCKWORK_OK);
    CHECK(messages() - messagesBefore == 3u);
    CHECK(bytes() - bytesBefore == 2u * ping.size() + sync.size());

    // A message the ring can never hold is refused, and is not counted.
    const auto over = messageOfBytes(clockwork::kDefaultLayout.profile.in_ring_bytes);
    REQUIRE(clockwork_client_send(c, over.ptr(), over.size(), 0) == CLOCKWORK_E_TOO_BIG);
    CHECK(messages() - messagesBefore == 3u);

    // The engine's entry for its host's messages sends through the client: counted once.
    REQUIRE(e.engine.ingest(ping.ptr(), ping.size(), 0) == CLOCKWORK_OK);
    CHECK(messages() - messagesBefore == 4u);
    CHECK(bytes() - bytesBefore == 3u * ping.size() + sync.size());

    clockwork_client_close(c);
}

// A host that cannot make a copy when one is requested returns the latest copy it made (a sandboxed engine does), so
// a reader can be returned one copy twice. The serial is how the reader tells.
TEST_CASE("client abi: a copy's serial counts the copies made through its handle, from 1", "[client][abi][copy]") {
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);
    const uint32_t size = clockwork_client_copy_bytes(c, CLOCKWORK_COPY_ARENA, nullptr, 0);
    REQUIRE(size >= sizeof(ClockworkCopyHeader));
    std::vector<uint8_t> out(size);
    ClockworkCopyHeader h{};
    for (uint32_t made = 1; made <= 3; ++made) {
        REQUIRE(clockwork_client_copy(c, CLOCKWORK_COPY_ARENA, nullptr, 0, out.data(), size) > 0);
        std::memcpy(&h, out.data(), sizeof h);
        CHECK(h.serial == made);
    }
    // A copy that is not made, because `out` is too small for it, is not counted.
    REQUIRE(clockwork_client_copy(c, CLOCKWORK_COPY_ARENA, nullptr, 0, out.data(), size - 1) == 0);
    REQUIRE(clockwork_client_copy(c, CLOCKWORK_COPY_ARENA, nullptr, 0, out.data(), size) > 0);
    std::memcpy(&h, out.data(), sizeof h);
    CHECK(h.serial == 4u);
    clockwork_client_close(c);
}

TEST_CASE("client abi: a copy requested with the state holds every byte up to the end of the guest's window but the audio streams",
          "[client][abi][copy][state]") {
    // For a reader that keeps a block the size of the arena and reads it as a reader of the arena in place does
    // (clockwork_client.h, "Copies"). The scope and tap rings are left out: a reader takes those as windows. So are
    // the guest's private regions, which follow its window.
    //
    // Every byte is compared with the engine's memory, so nothing may write that memory meanwhile. The host
    // drives this engine's control, so the engine starts no thread for it; the host's thread is stopped
    // here, and no block is rendered.
    Engine e([](ClockworkEngine::Config& cfg) { cfg.hostDrivesControl = true; });
    e.hostControl.stop();
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);
    const clockwork::Layout& L = clockwork::kDefaultLayout;
    const uint8_t* const arena = arenaBase(e);

    // A message in the ring before the copy is made, so the ring's region is not all zeros.
    const auto message = messageOfBytes(64);
    REQUIRE(clockwork_client_send(c, message.ptr(), message.size(), 0) == CLOCKWORK_OK);

    const ClockworkCopyWant want = { CLOCKWORK_COPY_TAP, 0, 8 };
    const uint32_t size = clockwork_client_copy_bytes(c, CLOCKWORK_COPY_STATE, &want, 1);
    const uint32_t windowOnly = clockwork_client_copy_bytes(c, 0, &want, 1);
    const uint32_t audio = L.audio_end - SCOPE_START;
    const uint32_t after = L.guest_public_end - L.audio_end;
    REQUIRE(L.guest_public_end < L.arena_bytes);   // the guest's config and persistent bytes follow its window
    REQUIRE(size == windowOnly + sizeof(ClockworkCopyState) + ((SCOPE_START + 7u) & ~7u) + ((after + 7u) & ~7u));
    std::vector<uint8_t> out(size + 8, 0xAA);
    const uint32_t n = clockwork_client_copy(c, CLOCKWORK_COPY_STATE, &want, 1, out.data(), size);
    REQUIRE(n > 0);
    REQUIRE(n <= size);
    CHECK(out[size] == 0xAA);

    ClockworkCopyHeader h{};
    std::memcpy(&h, out.data(), sizeof h);
    CHECK(h.version == CLOCKWORK_COPY_VERSION);
    CHECK(h.bytes == n);
    CHECK(h.arena_bytes == 0);
    CHECK(h.metrics_bytes == 0);
    CHECK(h.params_bytes == 0);
    REQUIRE(h.state_bytes == sizeof(ClockworkCopyState) + ((SCOPE_START + 7u) & ~7u) + after);
    ClockworkCopyState s{};
    std::memcpy(&s, out.data() + sizeof h, sizeof s);
    CHECK(s.arena_bytes == L.arena_bytes);
    CHECK(s.audio_offset == SCOPE_START);
    CHECK(s.audio_bytes == audio);
    CHECK(s.state_end == L.guest_public_end);

    // A reader's block: the two runs written at their offsets, the audio streams left as zeros.
    std::vector<uint8_t> block(s.arena_bytes, 0);
    const uint8_t* const runs = out.data() + sizeof h + sizeof s;
    std::memcpy(block.data(), runs, s.audio_offset);
    std::memcpy(block.data() + L.audio_end, runs + ((s.audio_offset + 7u) & ~7u), after);

    // The block reads as the arena in place: every byte before the audio streams, and every byte from their end to
    // the end of the guest's window. A failure gives the offset of the first byte that differs.
    CHECK(firstDifference(block.data(), arena, 0, SCOPE_START) == -1);
    CHECK(firstDifference(block.data(), arena, L.audio_end, L.guest_public_end) == -1);
    // The guest's window is in it, at its place.
    ClockworkRegion window{};
    REQUIRE(clockwork_client_region(c, CLOCKWORK_REGION_WINDOW, &window) == CLOCKWORK_OK);
    CHECK(static_cast<const uint8_t*>(window.base) - arena == L.guest_window_start);
    CHECK(L.guest_window_start + window.bytes == s.state_end);
    const auto* tables = reinterpret_cast<const ClockworkArenaHeader*>(block.data());
    CHECK(tables->magic == CLOCKWORK_ARENA_MAGIC);
    CHECK(tables->arena_bytes == L.arena_bytes);
    ClockworkRegion params{};
    REQUIRE(clockwork_client_region(c, CLOCKWORK_REGION_PARAMS, &params) == CLOCKWORK_OK);
    CHECK(clockwork_params_header(block.data() + (static_cast<const uint8_t*>(params.base) - arena)) != nullptr);
    // The message is in the copied ring, and the ring's write position with it.
    const RingCursors* const cursors = clockwork::cursors_in(block.data(), L);
    CHECK(cursors->in_head.load() == clockwork::cursors_in(const_cast<uint8_t*>(arena), L)->in_head.load());
    CHECK(cursors->in_head.load() > 0);
    bool ringHoldsBytes = false;
    for (uint32_t i = 0; i < L.profile.in_ring_bytes && !ringHoldsBytes; ++i) ringHoldsBytes = block[L.in_ring_start + i] != 0;
    CHECK(ringHoldsBytes);

    // The window that was wanted follows the state.
    ClockworkCopyWindow w{};
    std::memcpy(&w, out.data() + sizeof h + ((h.state_bytes + 7u) & ~7u), sizeof w);
    CHECK(w.source == CLOCKWORK_COPY_TAP);
    CHECK(w.slot == 0);

    // Not requested: not there.
    const uint32_t bare = clockwork_client_copy(c, 0, &want, 1, out.data(), size);
    REQUIRE(bare > 0);
    std::memcpy(&h, out.data(), sizeof h);
    CHECK(h.state_bytes == 0);
    CHECK(bare == sizeof h + sizeof w);

    clockwork_client_close(c);
}

// A copy is taken while the engine runs: its audio thread and its control
// thread go on writing the metrics the copy reads. Under the thread sanitizer
// this is the case that says the copy reads them as they are written, a word
// at a time; without it, it says only that a copy can be taken meanwhile.
TEST_CASE("client abi: a reader of copies made while the engine's threads run gets every reply once",
          "[client][abi][copy][state]") {
    // A native engine runs several threads. The one that takes the replies off the rings stores a ring's cursor
    // each time it takes one, at times the thread making a copy does not choose. So a copy reads the engine's words
    // as words, and the rings' cursors before the rings' storage (clockwork_client.h, "Copies").
    //
    // A reader keeps one block, writes each copy's two runs into it at their offsets, and reads the block as the
    // arena. Here the reader is a client opened on the block, with a tap on the block's egress. Each round sends a
    // ping and renders a block, so the engine's thread is taking the pong off the live ring while the round's copy
    // is made. The tap must give every pong once, whatever that thread has done to the cursors.
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);
    const clockwork::Layout& L = clockwork::kDefaultLayout;
    const uint32_t size = clockwork_client_copy_bytes(c, CLOCKWORK_COPY_STATE, nullptr, 0);
    REQUIRE(size > 0);
    std::vector<uint8_t> out(size);
    std::vector<uint8_t> block(L.arena_bytes, 0);
    // One copy, written into the block.
    const auto take = [&] {
        REQUIRE(clockwork_client_copy(c, CLOCKWORK_COPY_STATE, nullptr, 0, out.data(), size) > 0);
        ClockworkCopyState s{};
        std::memcpy(&s, out.data() + sizeof(ClockworkCopyHeader), sizeof s);
        REQUIRE(s.arena_bytes == L.arena_bytes);
        const uint32_t after = s.audio_offset + s.audio_bytes;
        const uint8_t* const runs = out.data() + sizeof(ClockworkCopyHeader) + sizeof s;
        std::memcpy(block.data(), runs, s.audio_offset);
        std::memcpy(block.data() + after, runs + ((s.audio_offset + 7u) & ~7u), s.state_end - after);
    };
    take();
    ClockworkClient* reader = clockwork_client_open_memory(block.data(), L.arena_bytes, &st);
    REQUIRE(st == CLOCKWORK_OK);
    ClockworkClientTap* tap = clockwork_client_tap_open(reader, CLOCKWORK_REGION_EGRESS, &st);
    REQUIRE(st == CLOCKWORK_OK);

    const auto ping = osc_test::message("/dummy/ping");
    const int rounds = 40;
    int pongs = 0;
    const auto readBlock = [&] {
        ClockworkClientMessage messages[8];
        for (uint32_t n = clockwork_client_tap_poll(tap, messages, 8); n > 0; n = clockwork_client_tap_poll(tap, messages, 8))
            for (uint32_t i = 0; i < n; ++i)
                if (messages[i].length >= 12 && std::memcmp(messages[i].bytes, "/dummy/pong", 12) == 0) ++pongs;
    };
    for (int round = 0; round < rounds; ++round) {
        REQUIRE(clockwork_client_send(c, ping.ptr(), ping.size(), 0) == CLOCKWORK_OK);
        e.engine.pumpAudioBlock();
        take();
        readBlock();
        INFO("after round " << round);
        REQUIRE(pongs == round + 1);   // the block that took the ping answered it, and the copy made next holds the pong
    }
    CHECK(clockwork_client_tap_missed(tap) == 0);
    clockwork_client_tap_close(tap);
    clockwork_client_close(reader);
    clockwork_client_close(c);
}

TEST_CASE("client abi: a copy is taken while the engine goes on counting", "[client][abi][copy][threads]") {
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);

    const auto received = [&] {
        uint32_t words[16] = {};
        clockwork_client_metrics(c, words, 16);
        return words[11];   // oscInMessagesReceived (metrics_schema.h)
    };
    const uint32_t before = received();

    // The engine kept busy: each sync is answered, and each answer the
    // control thread takes is counted in the metrics. The sender stays within
    // a few syncs of the answers taken: sent as fast as it can go, it gets
    // ahead of the control thread on a slow machine until the egress ring is
    // full and answers are dropped, which is not what this case is about.
    constexpr uint32_t kAhead = 32;
    std::jthread busy([&](const std::stop_token& stop) {
        uint32_t sent = 0;
        // The answers taken, read from the engine's own counter: the client
        // handle is the copying thread's (one handle is for one thread).
        const auto& taken_by_control = e.engine.getMetrics().osc_in_messages_received;
        while (!stop.stop_requested()) {
            // Other frames are taken too (what boot said), so the count of
            // answers taken can be ahead of the syncs sent.
            const uint32_t taken = taken_by_control.load(std::memory_order_relaxed) - before;
            if (sent > taken && sent - taken >= kAhead) {
                e.engine.pumpAudioBlock();   // the audio thread goes on meanwhile
                std::this_thread::yield();
                continue;
            }
            const auto sync = osc_test::message(CLOCKWORK_SYS("sync"), static_cast<int>(++sent));
            e.engine.sendOSC(sync.ptr(), sync.size());
            e.engine.pumpAudioBlock();
        }
    });

    const uint32_t parts = CLOCKWORK_COPY_ARENA | CLOCKWORK_COPY_METRICS | CLOCKWORK_COPY_PARAMS;
    const uint32_t size = clockwork_client_copy_bytes(c, parts, nullptr, 0);
    REQUIRE(size > sizeof(ClockworkCopyHeader));
    std::vector<uint8_t> out(size);
    uint32_t taken = 0;
    uint32_t tries = 0;
    // Copies all the while the control thread takes a few hundred answers:
    // the metric it counts them in is one of those the copy reads.
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (received() - before < 300 && std::chrono::steady_clock::now() < until) {
        ++tries;
        if (clockwork_client_copy(c, parts, nullptr, 0, out.data(), size) == size) ++taken;
    }
    busy.request_stop();
    busy.join();
    CHECK(received() - before >= 300);
    CHECK(taken == tries);
    clockwork_client_close(c);
}

TEST_CASE("client abi: a copy holds what a reader in place reads", "[client][abi][copy]") {
    // For a reader with no view of the arena (js/lib/copy.js reads it; the
    // node test copy.test.mjs holds it to JavaScript's reads sample for
    // sample). Here: the parts are the engine's bytes, a tap's window is
    // audio_tap_read's, and what cannot be copied is refused or says so.
    //
    // The copy is held to the live region byte for byte, so nothing may be
    // writing the region meanwhile: the control plane is the case's own, run
    // until what boot said has been taken (taking a frame counts it in the
    // metrics) and then left alone. Nothing ticks a pumped engine.
    Engine e([](ClockworkEngine::Config& cfg) { cfg.hostDrivesControl = true; });
    e.hostControl.stop();
    for (int i = 0; i < 4; ++i) e.engine.controlPass();
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);

    auto* slot = reinterpret_cast<shm_tap_stream*>(arenaBase(e) + clockwork::kDefaultLayout.taps_start + TAPS_HEADER_SIZE);
    shm_tap_stream_writer w(slot, clockwork::kDefaultLayout.profile.tap_ring_frames);
    w.activate(2);
    std::vector<float> l(256), r(256);
    for (uint32_t i = 0; i < 256; ++i) { l[i] = static_cast<float>(i); r[i] = -static_cast<float>(i); }
    const float* block[2] = { l.data(), r.data() };
    w.write(block, 256, 0);

    const ClockworkCopyWant wants[] = {
        { CLOCKWORK_COPY_TAP, 0, 64 },
        { CLOCKWORK_COPY_TAP, 1, 64 },              // never claimed
        { CLOCKWORK_COPY_TAP, 100000, 64 },         // no such slot
        { CLOCKWORK_COPY_SCOPE, 100000, 64 },
    };
    const uint32_t parts = CLOCKWORK_COPY_ARENA | CLOCKWORK_COPY_METRICS;
    const uint32_t size = clockwork_client_copy_bytes(c, parts, wants, 4);
    REQUIRE(size > sizeof(ClockworkCopyHeader));
    std::vector<uint8_t> out(size + 8, 0xAA);
    CHECK(clockwork_client_copy(c, parts, wants, 4, out.data(), size - 1) == 0);
    CHECK(clockwork_client_copy(c, parts | 0x80u, wants, 4, out.data(), size) == 0);
    CHECK(clockwork_client_copy(nullptr, parts, wants, 4, out.data(), size) == 0);
    CHECK(clockwork_client_copy_bytes(nullptr, parts, wants, 4) == 0);

    const uint32_t n = clockwork_client_copy(c, parts, wants, 4, out.data(), size);
    REQUIRE(n > 0);
    REQUIRE(n <= size);
    CHECK(out[size] == 0xAA);   // nothing past what was given
    ClockworkCopyHeader h{};
    std::memcpy(&h, out.data(), sizeof h);
    CHECK(h.magic == CLOCKWORK_COPY_MAGIC);
    CHECK(h.version == CLOCKWORK_COPY_VERSION);
    CHECK(h.bytes == n);
    CHECK(h.windows == 4);

    size_t at = sizeof h;
    const auto* arena = reinterpret_cast<const ClockworkArenaHeader*>(arenaBase(e));
    REQUIRE(h.arena_bytes == arena->header_bytes);
    CHECK(std::memcmp(out.data() + at, arenaBase(e), h.arena_bytes) == 0);
    at += (h.arena_bytes + 7u) & ~7u;
    ClockworkRegion metrics{}, window{};
    REQUIRE(clockwork_client_region(c, CLOCKWORK_REGION_METRICS, &metrics) == CLOCKWORK_OK);
    REQUIRE(clockwork_client_region(c, CLOCKWORK_REGION_WINDOW, &window) == CLOCKWORK_OK);
    REQUIRE(h.metrics_bytes >= metrics.bytes + window.bytes);
    {
        // Which metric word moved, if one did: said with the failure.
        std::vector<uint8_t> now(static_cast<const uint8_t*>(metrics.base), static_cast<const uint8_t*>(metrics.base) + metrics.bytes);
        std::string moved;
        for (uint32_t w = 0; w + 4 <= metrics.bytes; w += 4)
            if (std::memcmp(out.data() + at + w, now.data() + w, 4) != 0) moved += " " + std::to_string(w / 4);
        INFO("metric words that differ:" << moved);
        CHECK(moved.empty());
    }
    CHECK(std::memcmp(out.data() + at + metrics.bytes, window.base, window.bytes) == 0);
    at += (h.metrics_bytes + 7u) & ~7u;

    ClockworkCopyWindow tap{};
    std::memcpy(&tap, out.data() + at, sizeof tap);
    CHECK(tap.source == CLOCKWORK_COPY_TAP);
    CHECK(tap.slot == 0);
    CHECK(tap.channels == 2);
    CHECK(tap.frames == 64);
    CHECK(tap.write_position == 256);
    CHECK(tap.activations == 1);
    ClockworkAudioTapReader rd{};
    rd.struct_bytes = sizeof(rd);
    REQUIRE(clockwork_client_audio_tap_open(c, 0, &rd) == CLOCKWORK_OK);
    std::vector<float> inPlace(64 * TAP_STREAM_CHANNELS);
    uint32_t channels = 0;
    REQUIRE(clockwork_client_audio_tap_read(c, &rd, UINT64_MAX, 64, inPlace.data(), &channels) == 64);
    CHECK(std::memcmp(out.data() + at + sizeof tap, inPlace.data(), 64 * 2 * sizeof(float)) == 0);
    at += sizeof tap + 64 * 2 * sizeof(float);

    for (uint32_t i = 1; i < 4; ++i) {
        INFO("want " << i);
        ClockworkCopyWindow nothing{};
        std::memcpy(&nothing, out.data() + at, sizeof nothing);
        CHECK(nothing.source == wants[i].source);
        CHECK(nothing.slot == wants[i].slot);
        CHECK(nothing.channels == 0);
        CHECK(nothing.frames == 0);
        at += sizeof nothing;
    }
    CHECK(at == n);

    clockwork_client_close(c);
}

TEST_CASE("client abi: the clock arrives as one snapshot", "[client][abi]") {
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);

    ClockworkClientClock clk{};
    clk.struct_bytes = sizeof(clk);
    REQUIRE(clockwork_client_clock(c, &clk) == CLOCKWORK_OK);

    CHECK(clk.bpm > 0.0);
    CHECK(clk.meter_num > 0);
    CHECK(clk.meter_den > 0);

    // The beat maths is the library's, so every binding agrees to the bit
    // rather than each re-deriving it: one beat later is one beat later.
    const double t0 = clk.beat_origin_ntp;
    const double b0 = clockwork_client_beat_at(&clk, t0);
    const double b1 = clockwork_client_beat_at(&clk, t0 + 60.0 / clk.bpm);
    CHECK(b1 - b0 == Catch::Approx(1.0).epsilon(1e-9));

    clockwork_client_close(c);
}

// A client that places a timed message at an exact frame needs to know which
// frame is heard when, and the two read together: a frame count from one
// block beside an NTP from the next is a block out.
TEST_CASE("client abi: the sample clock says which frame is heard at which NTP, as one snapshot",
          "[client][abi]") {
    Engine e;
    ClockworkStatus st = CLOCKWORK_E_ARG;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(st == CLOCKWORK_OK);

    ClockworkClientSampleClock a{};
    a.struct_bytes = sizeof(a);
    REQUIRE(clockwork_client_sample_clock(c, &a) == CLOCKWORK_OK);
    CHECK(a.sample_rate == static_cast<uint32_t>(engine_test::kSampleRate));
    CHECK(a.output_latency_frames == 0);   // pumped: rendered is heard

    // A block later, the pair has moved together: a block's frames, and that
    // many frames' worth of NTP — to within what a double holds at NTP's
    // size (about 4e9 seconds, so steps of 0.48 us, a fiftieth of a frame).
    e.engine.pumpAudioBlock();
    ClockworkClientSampleClock b{};
    b.struct_bytes = sizeof(b);
    REQUIRE(clockwork_client_sample_clock(c, &b) == CLOCKWORK_OK);
    CHECK(b.engine_frames == a.engine_frames + clockwork_block_size(e.engine.core()));
    CHECK(b.dac_ntp - a.dac_ntp
          == Catch::Approx(double(clockwork_block_size(e.engine.core())) / engine_test::kSampleRate).margin(1e-6));

    // The frame-to-NTP arithmetic is the library's, so every binding agrees
    // to the bit: the snapshot's own frame is its own NTP, and either way of
    // reading the frame a block on gives the same instant.
    CHECK(clockwork_client_ntp_at_frame(&b, b.engine_frames) == b.dac_ntp);
    CHECK(clockwork_client_ntp_at_frame(&a, b.engine_frames)
          == Catch::Approx(b.dac_ntp).margin(1e-6));
    CHECK(clockwork_client_ntp_at_frame(&b, b.engine_frames + engine_test::kSampleRate)
          == Catch::Approx(b.dac_ntp + 1.0).margin(1e-6));

    clockwork_client_close(c);
}

// A pumped engine on a freewheel clock from a given origin hears frame f at
// origin + f / rate, in every run, whatever the wall clock says: what lets a
// client stamp a timed message for an exact frame and get the same render
// twice. Without an origin the clock starts where the wall clock is.
TEST_CASE("clock: from a freewheel origin, frame f is heard at origin + f / rate, run after run",
          "[client][abi][clock]") {
    constexpr double kOrigin = 3976214400.0;   // 2026-01-01T00:00:00Z, in NTP seconds
    const auto heard = [](double origin) {
        Engine e([origin](ClockworkEngine::Config& cfg) { cfg.freewheelOriginNtp = origin; });
        ClockworkStatus st = CLOCKWORK_E_ARG;
        ClockworkClient* c = openInProcess(e, &st);
        REQUIRE(st == CLOCKWORK_OK);
        e.pump(0.25);
        ClockworkClientSampleClock sc{};
        sc.struct_bytes = sizeof(sc);
        REQUIRE(clockwork_client_sample_clock(c, &sc) == CLOCKWORK_OK);
        clockwork_client_close(c);
        return sc;
    };

    const auto a = heard(kOrigin);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));   // another wall clock
    const auto b = heard(kOrigin);
    CHECK(a.engine_frames > 0);
    CHECK(a.dac_ntp == kOrigin + double(a.engine_frames) / engine_test::kSampleRate);   // exactly
    CHECK(b.engine_frames == a.engine_frames);
    CHECK(b.dac_ntp == a.dac_ntp);

    const auto wall = heard(0.0);
    CHECK(std::abs(wall.dac_ntp - wallClockNTP()) < 5.0);
}

TEST_CASE("client abi: opening rejects memory that cannot hold an engine",
          "[client][abi]") {
    // A caller that passes a buffer too small is a caller that has the wrong
    // pointer, and finding that out at open is cheaper than reading rubbish
    // out of the middle of something else.
    uint8_t tiny[64] = {};
    ClockworkStatus st = CLOCKWORK_OK;
    CHECK(clockwork_client_open_memory(tiny, sizeof tiny, &st) == nullptr);
    CHECK(st == CLOCKWORK_E_ARG);

    CHECK(clockwork_client_open_memory(nullptr, clockwork::kDefaultLayout.arena_bytes, &st) == nullptr);
    CHECK(st == CLOCKWORK_E_ARG);

    // And every status has words, because a binding raising an exception has
    // to put something in it.
    CHECK(std::string(clockwork_client_status_text(CLOCKWORK_E_TOO_BIG)).size() > 0);
}

// ── The two ways this engine says where its rings are ────────────────────────
//
// A client takes the layout FROM THE SEGMENT (ShmReaderLayout::from_arena, via
// shm_segment_client): "the ENGINE's layout, not this build's", so a client
// built separately still finds the rings. The audio thread does not — its drain
// addresses them with compile-time constants:
//
//     clockwork_drain_ring(arenaBase(e) + clockwork::kDefaultLayout.in_ring_start, clockwork::kDefaultLayout.profile.in_ring_bytes,
//                          &cursors->in_head, &cursors->in_tail, ...)
//
// Two sources of truth for one address. They agree only while the table the
// engine publishes matches the constants the engine compiled. If they
// diverge, a client's send lands where the drain never looks, so the ring the
// engine reads stays empty: nothing is dropped and nothing is corrupted, and
// the only visible symptom is that messages are never answered.
//
// Asserted here rather than inferred from a timeout downstream.
TEST_CASE("the arena's published layout is the one the audio thread compiled",
          "[client][layout]") {
    Engine e;   // boots the engine, which writes the arena header

    ShmReaderLayout table{};
    const char* why = nullptr;
    REQUIRE(ShmReaderLayout::from_arena(arenaBase(e), clockwork::kDefaultLayout.arena_bytes, table, &why));
    INFO("from_arena refused: " << (why ? why : "-"));

    const ShmReaderLayout k = ShmReaderLayout::from_layout(clockwork::kDefaultLayout);

    // The ingress path first: this is the one whose disagreement would strand a
    // client's traffic where the drain cannot see it.
    CHECK(table.control_offset == k.control_offset);
    CHECK(table.control_bytes  == k.control_bytes);
    CHECK(table.in_ring_offset == k.in_ring_offset);
    CHECK(table.in_ring_size   == k.in_ring_size);

    // And the rest of the boundary, for the same reason one step removed.
    CHECK(table.out_ring_offset     == k.out_ring_offset);
    CHECK(table.out_ring_size       == k.out_ring_size);
    CHECK(table.nrt_out_ring_offset == k.nrt_out_ring_offset);
    CHECK(table.nrt_out_ring_size   == k.nrt_out_ring_size);
    CHECK(table.metrics_offset      == k.metrics_offset);
    CHECK(table.metrics_bytes       == k.metrics_bytes);
    CHECK(table.blob_size           == k.blob_size);
}

// ── A client's base, across a cold device swap ───────────────────────────────
//
// A client caches the arena base it was opened over (ClientImpl::base, from
// clockwork_lanes_base(core)). A cold device switch runs rebuild_dsp -> init_memory,
// and init_memory is what resolves that base. If a swap re-points the arena,
// every client opened before it writes into memory the audio thread has
// stopped reading, and the write still succeeds because the layouts are
// identical: the callback keeps ticking, nothing is dropped or corrupted,
// and nothing arrives.
//
// test_cold_swap_recovery.cpp drives the engine through ingest(), which never
// goes near a client's cached base, so this case sends through a client.
//
// It exercises a voluntary switchDevice. The watchdog's recovery of a device
// that produces no callbacks reaches the same function by another entry;
// this case pins the base across the swap, not that entry.
TEST_CASE("a client still reaches the engine after a cold device swap",
          "[client][coldswap]") {
    Engine e;
    ClockworkStatus st = CLOCKWORK_OK;
    ClockworkClient* c = openInProcess(e, &st);
    REQUIRE(c != nullptr);

    // The pattern the cases above prove works: send through the ABI, and let
    // the fixture wait for the guest's answer.
    const auto pingReaches = [&]() {
        const auto ping = osc_test::message("/dummy/ping");
        if (clockwork_client_send(c, ping.ptr(), ping.size(), 0x5a5a) != CLOCKWORK_OK) return false;
        osc_test::ParsedReply r;
        return e.reply("/dummy/pong", r);
    };

    REQUIRE(pingReaches());   // the harness itself works before anything is swapped

    // The same call the recovery path makes when a device produces no callbacks.
    const auto r = e.engine.switchDevice("", 44100);
    INFO("switchDevice success=" << r.success);

    // The base the client cached must still be the base the drain reads. If
    // this fails, a client opened before a swap is deaf afterwards — and
    // nothing about the send says so.
    CHECK(pingReaches());     // and the client is not deaf afterwards

    clockwork_client_close(c);
}

// The lanes, from an in-process handle: the arena's table says where the
// engine put them (its own process, when there is no command segment), and
// a handle in that process resolves them — writable assets, readable
// returns. A product's front (SuperSonic's Commands) is built on this.
TEST_CASE("client abi: an in-process handle reaches the lanes the engine carved", "[client][abi][lanes]") {
    Engine fx;
    ClockworkStatus st = CLOCKWORK_E_NOT_FOUND;
    ClockworkClient* c = openInProcess(fx, &st);
    REQUIRE(c != nullptr);

    ClockworkRegion assets {};
    REQUIRE(clockwork_client_region(c, CLOCKWORK_REGION_ASSETS, &assets) == CLOCKWORK_OK);
    CHECK(assets.writable == 1);
    CHECK(assets.bytes == fx.engine.guestAssetsBytes());
    CHECK(static_cast<uint8_t*>(assets.base) == fx.engine.guestAssets());
    static_cast<uint8_t*>(assets.base)[64] = 0x5E;
    CHECK(fx.engine.guestAssets()[64] == 0x5E);

    ClockworkRegion returns {};
    REQUIRE(clockwork_client_region(c, CLOCKWORK_REGION_RETURNS, &returns) == CLOCKWORK_OK);
    CHECK(returns.writable == 0);
    CHECK(returns.bytes == fx.engine.guestReturnsBytes());
    CHECK(static_cast<const uint8_t*>(returns.base) == fx.engine.guestReturns());
    clockwork_client_close(c);
}

// A host's own handle over a running engine: what a product's front is built
// on in-process (SuperSonic's Commands), the same handle a peer has over the
// plane. Each caller gets its own, so a front's reservations and polls never
// share a handle with the engine's egress drain.
TEST_CASE("client abi: the engine hands out client handles of its own", "[client][abi]") {
    Engine fx;
    ClockworkClient* mine = fx.engine.newClient();
    REQUIRE(mine != nullptr);
    ClockworkClient* theirs = fx.engine.newClient();
    REQUIRE(theirs != nullptr);
    CHECK(mine != theirs);
    CHECK(mine != fx.engine.egressClient());

    const auto ping = osc_test::message("/dummy/ping");
    REQUIRE(clockwork_client_send(mine, ping.ptr(), ping.size(), 0xC11E) == CLOCKWORK_OK);
    osc_test::ParsedReply r;
    CHECK(fx.reply("/dummy/pong", r));
    clockwork_client_close(theirs);
    clockwork_client_close(mine);

    // Before init there is no arena to hand out.
    ClockworkEngine cold;
    CHECK(cold.newClient() == nullptr);
}
