// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_control_plane_liveness.cpp — asking for notifications must not
 * touch the audio device.
 *
 * A device report on every /clockwork/notify would put a device enumeration
 * (on Windows, every device through COM, which virtual drivers can make
 * slow) in the path of the boot handshake, and the next /clockwork/notify
 * (a client that came back) would then wait behind that probe. A client
 * that wants the device list asks for it (/clockwork/devices/report).
 */
#include <catch2/catch_test_macros.hpp>
#include "EngineFixture.h"
#include "clockwork_prefix.h"
#include "shared_memory.h"
#include "ring/ring.h"
#include <chrono>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>
#ifndef _WIN32
#include "StreamTestClient.h"
#include <poll.h>
#include "comms/StreamOscTransport.h"
#endif

TEST_CASE("Notify registration is device-free", "[control][notify]") {
    EngineFixture fix;

    OscReply r;
    fix.send(osc_test::message("/clockwork/notify"));
    REQUIRE(fix.waitForReply("/clockwork/notify.reply", r));

    // No device traffic may follow a registration — the list only arrives when
    // a client asks for it.
    REQUIRE_FALSE(fix.waitForReply("/clockwork/devices", r, 250));
}

TEST_CASE("Notify registration stays device-free each time it is asked",
          "[control][notify]") {
    EngineFixture fix;

    // The client asks again, as one that came back does: asking again must
    // not mean a fresh probe.
    for (int i = 0; i < 3; ++i) {
        OscReply r;
        fix.send(osc_test::message("/clockwork/notify"));
        REQUIRE(fix.waitForReply("/clockwork/notify.reply", r));
        REQUIRE_FALSE(fix.waitForReply("/clockwork/devices", r, 100));
    }
}

namespace {
// Whether `address` has been answered, waiting up to `ms` of wall clock and
// rendering NO audio block meanwhile: what a client gets while the device is
// stopped, stalled or still coming up.
bool answeredWithoutAudio(EngineFixture& fix, const char* address, int ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < deadline) {
        for (const auto& r : fix.allReplies())
            if (r.address == address) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

// Polls `ok` until it returns true or `ms` of wall time have passed. The time limit only stops a hang.
bool waitFor(const std::function<bool()>& ok, int ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!ok()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}
} // namespace

TEST_CASE("Clockwork's own control verbs are answered while no audio block renders; the audio thread's wait for one",
          "[control][notify][control-ring]") {
    // The boot handshake is a control verb: a client registers and waits. Its
    // answer must not ride the audio thread, or a device that stops right
    // after boot, or a reopen that blocks inside the driver, leaves it
    // unanswered (docs/RESTARTS.md, "The control ring"). Here no block
    // renders at all — the pump is the case's, and the case never pumps.
    auto cfg = EngineFixture::defaultConfig();
    cfg.manualAudioPump = true;
    EngineFixture fix(cfg);

    fix.send(osc_test::message(CLOCKWORK_SYS("notify")));
    CHECK(answeredWithoutAudio(fix, CLOCKWORK_SYS("notify.reply"), 2000));
    fix.send(osc_test::message(CLOCKWORK_SYS("clock/tempo/get"), int32_t{1}));
    CHECK(answeredWithoutAudio(fix, CLOCKWORK_SYS("clock/tempo.reply"), 2000));

    // A verb the audio thread performs — the liveness ping, the ordering
    // barrier — is the block's, as it should be: it says the audio thread is
    // alive, and arrives once a block renders.
    fix.send(osc_test::message(CLOCKWORK_SYS("ping")));
    CHECK_FALSE(answeredWithoutAudio(fix, CLOCKWORK_SYS("pong"), 300));
    fix.pumpBlock(2);
    CHECK(answeredWithoutAudio(fix, CLOCKWORK_SYS("pong"), 2000));
}

// The control pass runs when something wakes it: a block, a write, a peer.
// Nothing wakes it on a timer, so an engine with no audio and no traffic runs
// no pass, and one block is one wake.
TEST_CASE("control pass: an idle engine runs no pass, and a block wakes it",
          "[control][control-ring][wake]") {
    auto cfg = EngineFixture::defaultConfig();
    if (!cfg.manualAudioPump || cfg.hostDrivesControl)
        SKIP("needs the engine's own control pass and no audio thread");
    EngineFixture fix(cfg);
    auto& engine = fix.engine();

    // Wait for the passes run during boot to finish. After that, with no traffic, no pass should run at all.
    REQUIRE(waitFor([&] { return engine.controlIdle(); }, 10000));
    const uint64_t idle = engine.controlPasses();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(engine.controlPasses() == idle);   // a 1 ms timer would run a hundred
    CHECK(engine.controlIdle());

    // One audio block should cause exactly one pass. Count once the thread is idle again.
    engine.pumpAudioBlock();
    REQUIRE(waitFor([&] { return engine.controlPasses() > idle && engine.controlIdle(); }, 10000));
    CHECK(engine.controlPasses() == idle + 1);
}

// The device list is available on request: only the unsolicited probe is
// absent, not the feature.
TEST_CASE("Device report is still delivered when asked for", "[control][notify]") {
    EngineFixture fix;

    OscReply r;
    fix.send(osc_test::message("/clockwork/notify"));
    REQUIRE(fix.waitForReply("/clockwork/notify.reply", r));

    fix.send(osc_test::message("/clockwork/devices/report"));
    REQUIRE(fix.waitForReply("/clockwork/devices", r, 2000));
}

#ifndef _WIN32
// A stream client (TCP, UDS, a pipe, shared memory) has no port to name:
// the client is its connection. One that names a port anyway (a client
// written for a datagram command port, which named the port it wanted the
// list on) is subscribed all the same.
TEST_CASE("Device report reaches a stream client that names a port",
          "[control][notify][transport]") {
    StreamOscTransport tcp;
    ClockworkEngine engine;
    engine.onDebug = [](const std::string&) {};
    tcp.setIngest([&engine](const uint8_t* d, uint32_t n) {
        engine.ingest(d, n, 0);
    });
    tcp.initialiseTcp(0, "127.0.0.1");
    tcp.setSecret(testSecret());
    engine.setTransport(&tcp);
    auto cfg = EngineFixture::defaultConfig();
    cfg.hostDrivesControl = false;   // the engine runs its own control pass
    engine.init(cfg);
    REQUIRE(tcp.start());

    const int fd = connectTcp(tcp.boundPort());
    writeFramed(fd, osc_test::message(CLOCKWORK_SYS("devices/report"), 57120).data);
    // Pumped: the list is published as the audio thread renders, so a block a
    // poll until the socket has a frame, then the frame (readFramed blocks).
    bool heard = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!heard && std::chrono::steady_clock::now() < deadline) {
        engine.pumpAudioBlock();
        pollfd pfd{ fd, POLLIN, 0 };
        if (::poll(&pfd, 1, 2) <= 0) continue;
        const auto frame = readFramed(fd);
        if (frame.empty()) break;
        heard = osc_test::parseAddress(frame.data(), static_cast<uint32_t>(frame.size()))
             == CLOCKWORK_SYS("devices");
    }
    close(fd);
    engine.shutdown();
    tcp.stop();
    CHECK(heard);
}

// One client: everything the engine sends out is for it. A message nobody
// asked for by name (here the guest's answer to a command that carried no
// token) reaches a client that has asked to be told nothing.
TEST_CASE("Everything on the egress reaches the one client, whoever asked",
          "[control][egress][transport]") {
    StreamOscTransport tcp;
    ClockworkEngine engine;
    engine.onDebug = [](const std::string&) {};
    tcp.setIngest([&engine](const uint8_t* d, uint32_t n) {
        engine.ingest(d, n, 0);
    });
    tcp.initialiseTcp(0, "127.0.0.1");
    tcp.setSecret(testSecret());
    engine.setTransport(&tcp);
    auto cfg = EngineFixture::defaultConfig();
    cfg.hostDrivesControl = false;
    engine.init(cfg);
    REQUIRE(tcp.start());

    const int fd = connectTcp(tcp.boundPort());
    // The client is whoever is connected: one frame from it, answered.
    writeFramed(fd, osc_test::message("/dummy/ping").data);
    auto hears = [&](const char* address) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            engine.pumpAudioBlock();
            pollfd pfd{ fd, POLLIN, 0 };
            if (::poll(&pfd, 1, 2) <= 0) continue;
            const auto frame = readFramed(fd);
            if (frame.empty()) return false;
            if (osc_test::parseAddress(frame.data(), static_cast<uint32_t>(frame.size())) == address) return true;
        }
        return false;
    };
    REQUIRE(hears("/dummy/pong"));

    const auto ping = osc_test::message("/dummy/ping");
    REQUIRE(engine.ingest(ping.ptr(), ping.size(), 0) == CLOCKWORK_OK);
    const bool heard = hears("/dummy/pong");
    close(fd);
    engine.shutdown();
    tcp.stop();
    CHECK(heard);
}
#endif

// Device commands run on the device worker rather than the gateway, so the
// thing to pin is that their replies still arrive.
TEST_CASE("Offloaded device commands still reply", "[control][notify]") {
    EngineFixture fix;
    OscReply r;

    // The report only goes to notify subscribers, so register first — same as
    // a real client does before asking for device state.
    fix.send(osc_test::message("/clockwork/notify"));
    REQUIRE(fix.waitForReply("/clockwork/notify.reply", r));

    fix.send(osc_test::message("/clockwork/devices/mode", "system"));
    REQUIRE(fix.waitForReply("/clockwork/devices/mode.reply", r, 2000));

    fix.send(osc_test::message("/clockwork/devices/report"));
    REQUIRE(fix.waitForReply("/clockwork/devices", r, 2000));
}

// The control thread is the sole non-RT consumer: whatever it does while
// handling a registration is time every other command spends unanswered.
// Device work takes the swap gate, so the registrations are made
// while a swap holds it: each is answered all the same, where inline device
// work (a probe of every device) would wait for the swap and never answer.
// Structural, not a duration a loaded machine can overrun
// (test_gateway_swap_gate.cpp holds the same line for every device question).
TEST_CASE("Registering for notifications does not park the control thread",
          "[control][blocking][notify]") {
    EngineFixture fix;
    auto swap = fix.engine().testHoldSwapGate();

    // Five registrations during a real boot; none may wait behind
    // another's device work.
    for (int i = 0; i < 5; ++i) {
        OscReply r;
        fix.send(osc_test::message("/clockwork/notify"));
        REQUIRE(fix.waitForReply("/clockwork/notify.reply", r, 30000));
    }
}

TEST_CASE("control ring: a pass with more answers than the egress ring holds loses none — the rest wait for the next pass",
          "[control][control-ring]") {
    // The control pass answers every verb in the control ring in one pass,
    // and a verb's replies go to the engine's egress ring, which is finite
    // (clockwork::kDefaultLayout.profile.nrt_out_ring_bytes) and refuses a reply with no room. A ring of verbs
    // whose replies are larger than the verbs themselves can overflow it, and
    // the line logging a refusal rides the same full ring. The pass leaves a
    // verb in the control ring while the egress ring lacks room for its
    // answer, and answers it on the next pass, once the egress has been
    // drained.
    ClockworkEngine engine;
    std::mutex mu;
    std::vector<std::vector<uint8_t>> replies;
    engine.onDebug = [](const std::string&) {};
    engine.onReply = [&](const uint8_t* d, uint32_t n, uint32_t) {
        std::lock_guard<std::mutex> lock(mu);
        replies.emplace_back(d, d + n);
    };
    auto cfg = EngineFixture::defaultConfig();
    cfg.manualAudioPump   = true;
    cfg.hostDrivesControl = true;   // no pass runs until this case runs one
    engine.init(cfg);
    engine.pumpAudioBlock();

    // The time verb's answer is larger than its question (an int64 and a
    // longer address): a full control ring of them answers with more bytes
    // than the egress ring holds.
    const auto ask = osc_test::message(CLOCKWORK_SYS("clock/time/now/get"));
    int sent = 0;
    while (engine.ingest(ask.ptr(), ask.size(), 0) == CLOCKWORK_OK) ++sent;
    REQUIRE(sent > 0);

    auto answered = [&] {
        std::lock_guard<std::mutex> lock(mu);
        int n = 0;
        for (const auto& r : replies)
            if (osc_test::parseAddress(r.data(), static_cast<uint32_t>(r.size()))
                == CLOCKWORK_SYS("clock/time/now.reply")) ++n;
        return n;
    };
    // As many passes as it takes — a desktop's ring takes hundreds of answers
    // a pass, the smallest profile's a few — while each pass answers more:
    // a pass that answered nothing, fifty times running, is a verb held for
    // good.
    for (int idle = 0; answered() < sent && idle < 50;) {
        const int before = answered();
        REQUIRE(engine.controlPass());
        idle = answered() > before ? 0 : idle + 1;
    }
    CHECK(answered() == sent);

    // The case bites only while the answers outgrow the egress ring: each
    // takes its bytes, the engine's time before them and the ring's frame header (ring.h).
    size_t answerBytes = 0;
    { std::lock_guard<std::mutex> lock(mu); if (!replies.empty()) answerBytes = replies.front().size(); }
    const uint64_t footprint = (sizeof(Message) + REPLY_TIME_BYTES + answerBytes + 3u) & ~uint64_t{3};
    CHECK(static_cast<uint64_t>(sent) * footprint > clockwork::kDefaultLayout.profile.nrt_out_ring_bytes);
    checkNoEgressLost(engine);   // the pass waited for room: nothing was refused
    engine.shutdown();
}
