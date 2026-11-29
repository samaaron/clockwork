// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_embed_device.cpp — clockwork_embed_boot: an engine in your process
 * that opens the device and ticks itself, and the client it hands back.
 */
#include <catch2/catch_test_macros.hpp>
#include "ClockworkEngine.h"
#include "FakeAudioDevice.h"
#include "OscTestUtils.h"
#include "clockwork_embed.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

// The embed API names no device layer — a host hands it a config and gets a
// handle — so these cases run it on the fake system through the process
// default drivers (ClockworkEngine::setDefaultDrivers): two
// drivers, each with a device that ticks on a thread of its own, as the
// platform's would. They never open the machine's own output, which would
// change its rate and buffer under whatever is playing
// (test/RealDeviceGuard.h); the one case about the real device is hidden
// below. The guard reinstalls its refusing factory when each case ends.
struct OnFakeDevices {
    std::shared_ptr<fake_audio::FakeSystem> sys = fake_audio::makeSimpleSystem();
    OnFakeDevices() {
        auto second = std::make_shared<fake_audio::FakeDeviceSpec>();
        second->name = "Fake Other Speakers";
        second->maxInputChannels = 0;
        sys->types.push_back({ "FakeOtherDriver", { second }, 0 });
        ClockworkEngine::setDefaultDrivers(fake_audio::makeDrivers(sys));
    }
};

} // namespace

TEST_CASE("embed: boot opens the device, ticks itself, answers through its client, and closes", "[embed][engine]") {
    OnFakeDevices devices;
    ClockworkEmbedConfig cfg {};
    cfg.struct_bytes = sizeof cfg;
    cfg.sample_rate  = 48000;
    cfg.app_name     = "clockwork-embed-test";
    ClockworkStatus st = CLOCKWORK_OK;
    ClockworkEmbed* h = clockwork_embed_boot(&cfg, &st);
    REQUIRE(h != nullptr);
    CHECK(st == CLOCKWORK_OK);
    ClockworkClient* c = clockwork_embed_client(h);
    REQUIRE(c != nullptr);
    CHECK(clockwork_embed_block_size(h) > 0);

    // The fake system (OnFakeDevices) always has a device, so the engine must
    // have opened one. (Until 29 Nov 2026 a case found none, warned and
    // skipped the checks below: a stance from when these ran on the machine's
    // own device, which a CI runner may lack, and since 16 Oct 2026, on the
    // fake system, a way for a broken device path to pass.)
    ClockworkEmbedDevice opened {};
    opened.struct_bytes = sizeof opened;
    REQUIRE(clockwork_embed_device(h, &opened) == CLOCKWORK_OK);
    INFO("the engine booted on the fake system but opened no device");
    REQUIRE(opened.device[0] != '\0');
    REQUIRE(opened.buffer_frames > 0);

    // It ticks: the process count climbs with no render from us. Polled
    // rather than slept on a fixed window, because the first blocks of a
    // device start are warmup callbacks that emit silence without ticking
    // (ClockworkProcessor, mCallbackCount < 4), so how long the count takes
    // to move is the hardware buffer's period times four — 43 ms on a
    // 512-frame device, 213 ms on the 2560-frame buffer Windows' DirectSound
    // default hands out, which a fixed 200 ms sleep loses to. The bound is
    // one only a device that never ticks reaches.
    const auto boundFromNow = [] { return std::chrono::steady_clock::now() + std::chrono::seconds(30); };
    {
        uint32_t m1[4] = {}, m2[4] = {};
        REQUIRE(clockwork_client_metrics(c, m1, 4) >= 1);
        for (const auto until = boundFromNow(); std::chrono::steady_clock::now() < until;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            REQUIRE(clockwork_client_metrics(c, m2, 4) >= 1);
            if (m2[0] > m1[0]) break;
        }
        CHECK(m2[0] > m1[0]);
    }
    CHECK(clockwork_embed_render(h, nullptr, 0, nullptr, 0, 64) == 0);   // a device host renders itself

    // And it answers.
    {
        const auto ping = osc_test::message("/dummy/ping");
        REQUIRE(clockwork_client_send(c, ping.ptr(), ping.size(), 0x5a5a) == CLOCKWORK_OK);
        bool pong = false;
        for (const auto until = boundFromNow(); !pong && std::chrono::steady_clock::now() < until;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            ClockworkClientMessage m[8];
            const uint32_t n = clockwork_client_poll(c, m, 8);
            for (uint32_t k = 0; k < n; ++k)
                if (osc_test::parseAddress(m[k].bytes, m[k].length) == "/dummy/pong") pong = true;
        }
        CHECK(pong);
    }

    // A second boot while this one runs is an engine of its own, on a device
    // of its own, and closing one leaves the other.
    ClockworkEmbed* beside = clockwork_embed_boot(&cfg, &st);
    REQUIRE(beside != nullptr);
    CHECK(st == CLOCKWORK_OK);
    CHECK(clockwork_embed_client(beside) != c);
    clockwork_embed_close(h);
    CHECK(clockwork_embed_client(beside) != nullptr);
    clockwork_embed_close(beside);
}

// The device an engine booted on, read back through the door.
static ClockworkEmbedDevice deviceOf(ClockworkEmbed* h) {
    ClockworkEmbedDevice d {};
    d.struct_bytes = sizeof d;
    REQUIRE(clockwork_embed_device(h, &d) == CLOCKWORK_OK);
    return d;
}

static ClockworkEmbed* bootOn(const char* driver, ClockworkStatus* st) {
    ClockworkEmbedConfig cfg {};
    cfg.struct_bytes = sizeof cfg;
    cfg.sample_rate  = 48000;
    cfg.app_name     = "clockwork-embed-test";
    cfg.driver       = driver;
    return clockwork_embed_boot(&cfg, st);
}

TEST_CASE("embed: boot reports the device it opened, and opens the driver it is asked for", "[embed][engine]") {
    OnFakeDevices devices;
    ClockworkStatus st = CLOCKWORK_OK;

    // The platform default, whatever it is here, and a full account of it.
    ClockworkEmbed* h = bootOn(nullptr, &st);
    REQUIRE(h != nullptr);
    const ClockworkEmbedDevice dflt = deviceOf(h);

    // The fake system always has a device (until 29 Nov 2026 a case that found
    // none warned and returned, a stance from before it ran on the fake system).
    INFO("the engine booted on the fake system but opened no device");
    REQUIRE(dflt.device[0] != 0);
    REQUIRE(dflt.buffer_frames > 0);

    CHECK(dflt.driver[0] != 0);
    CHECK(dflt.device[0] != 0);
    CHECK(dflt.sample_rate > 0.0);
    CHECK(dflt.buffer_frames > 0);
    CHECK(dflt.block_frames == clockwork_embed_block_size(h));
    CHECK(dflt.output_channels >= 1);
    // A struct that says it is smaller than this build's is refused, zeroed.
    ClockworkEmbedDevice small {};
    small.struct_bytes = 4;
    CHECK(clockwork_embed_device(h, &small) == CLOCKWORK_E_ARG);
    CHECK(small.driver[0] == 0);
    clockwork_embed_close(h);
    const std::string defaultDriver = dflt.driver;

    // Asked for by its own name: the same driver.
    h = bootOn(defaultDriver.c_str(), &st);
    REQUIRE(h != nullptr);
    CHECK(std::string(deviceOf(h).driver) == defaultDriver);
    clockwork_embed_close(h);

    // Resolution is case-insensitive when that is unambiguous.
    std::string lower = defaultDriver;
    for (auto& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    h = bootOn(lower.c_str(), &st);
    REQUIRE(h != nullptr);
    CHECK(std::string(deviceOf(h).driver) == defaultDriver);
    clockwork_embed_close(h);

    // A name that is nothing keeps the default rather than refusing to boot.
    h = bootOn("no-such-driver", &st);
    REQUIRE(h != nullptr);
    CHECK(st == CLOCKWORK_OK);
    CHECK(std::string(deviceOf(h).driver) == defaultDriver);
    clockwork_embed_close(h);

    // A second driver beside the default, so the field can be seen to
    // CHOOSE, not merely to repeat the default.
    h = bootOn("FakeOtherDriver", &st);
    REQUIRE(h != nullptr);
    CHECK(std::string(deviceOf(h).driver) == "FakeOtherDriver");
    CHECK(std::string(deviceOf(h).device) == "Fake Other Speakers");
    clockwork_embed_close(h);
}

// Every /clockwork/debug line `c` has for us, as text, read until none is
// there for `settle`.
static std::vector<std::string> debugLines(ClockworkClient* c, std::chrono::milliseconds settle) {
    std::vector<std::string> lines;
    auto quietUntil = std::chrono::steady_clock::now() + settle;
    while (std::chrono::steady_clock::now() < quietUntil) {
        ClockworkClientMessage m[16];
        const uint32_t n = clockwork_client_poll(c, m, 16);
        if (n == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        quietUntil = std::chrono::steady_clock::now() + settle;
        for (uint32_t i = 0; i < n; ++i) {
            const auto r = osc_test::parseReply(m[i].bytes, m[i].length);
            if (r.address == "/clockwork/debug") lines.push_back(r.argString(0));
        }
    }
    return lines;
}

static bool anySays(const std::vector<std::string>& lines, const char* text) {
    return std::any_of(lines.begin(), lines.end(),
                       [text](const std::string& l) { return l.find(text) != std::string::npos; });
}

// An engine's log is its own (docs/ENGINES.md): what another engine in
// the process says while booting, on its own threads, lands on its ring and
// nowhere else. The line pinned is one every boot says from the engine's
// own thread, outside any block.
TEST_CASE("embed: an engine's log carries its own lines and none of another engine's", "[embed][engine]") {
    OnFakeDevices devices;
    ClockworkStatus st = CLOCKWORK_OK;
    ClockworkEmbed* a = bootOn(nullptr, &st);
    REQUIRE(a != nullptr);
    ClockworkClient* ca = clockwork_embed_client(a);
    const auto aBoot = debugLines(ca, std::chrono::milliseconds(200));
    REQUIRE(anySays(aBoot, "[device-setup] available drivers"));

    ClockworkEmbed* b = bootOn("FakeOtherDriver", &st);
    REQUIRE(b != nullptr);
    const auto bBoot = debugLines(clockwork_embed_client(b), std::chrono::milliseconds(200));
    CHECK(anySays(bBoot, "[device-setup] available drivers"));

    const auto aAfter = debugLines(ca, std::chrono::milliseconds(200));
    for (const auto& l : aAfter) INFO("a heard: " << l);
    CHECK_FALSE(anySays(aAfter, "[device-setup] available drivers"));

    clockwork_embed_close(b);
    clockwork_embed_close(a);
}

TEST_CASE("embed: boot opens the machine's own device and ticks", "[.hardware][embed]") {
    // The one claim that needs the hardware: run by name, never by default
    // (test/RealDeviceGuard.h). On a runner with no device it says so.
    ClockworkEmbedConfig cfg {};
    cfg.struct_bytes = sizeof cfg;
    cfg.sample_rate  = 48000;
    cfg.app_name     = "clockwork-embed-hardware-test";
    ClockworkStatus st = CLOCKWORK_OK;
    ClockworkEmbed* h = clockwork_embed_boot(&cfg, &st);
    REQUIRE(h != nullptr);
    CHECK(st == CLOCKWORK_OK);
    const ClockworkEmbedDevice opened = deviceOf(h);
    if (opened.device[0] == 0 || opened.buffer_frames == 0) {
        WARN("no audio device opened here; nothing to tick");
    } else {
        ClockworkClient* c = clockwork_embed_client(h);
        REQUIRE(c != nullptr);
        uint32_t m1[4] = {}, m2[4] = {};
        REQUIRE(clockwork_client_metrics(c, m1, 4) >= 1);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            REQUIRE(clockwork_client_metrics(c, m2, 4) >= 1);
            if (m2[0] > m1[0]) break;
        }
        CHECK(m2[0] > m1[0]);
    }
    clockwork_embed_close(h);
}

// ── The Rust boot test's path, in C++ where everything is reachable ──────────
//
// rust/clockwork-client/tests/boot.rs does exactly this — boot NO_INPUT, send
// /dummy/ping through the embed's client, wait for the pong. Mirrored here
// because a C++ case can be stepped through, printed from, and read. The
// fault it separates: a client send that returns OK while the ring the audio
// thread reads stays empty (ticks climbing, messages_processed and the in
// ring's used/peak not moving, nothing dropped or corrupted) means the write
// and the read are not addressing the same memory, although the published
// layout matches this build's constants (test_client_abi.cpp) and
// clockwork_lanes_base() is the global the drain addresses. If this fails,
// the fault is in the engine; if it passes while the Rust test fails, the
// difference is in the binding.
TEST_CASE("embed: a client send reaches the engine's ingress", "[embed][engine][ingress]") {
    OnFakeDevices devices;
    ClockworkEmbedConfig cfg {};
    cfg.struct_bytes = sizeof cfg;
    cfg.sample_rate  = 48000;
    cfg.app_name     = "clockwork-embed-ingress";
    cfg.flags        = CLOCKWORK_EMBED_NO_INPUT;   // as the Rust test boots
    ClockworkStatus st = CLOCKWORK_OK;
    ClockworkEmbed* h = clockwork_embed_boot(&cfg, &st);
    REQUIRE(h != nullptr);
    ClockworkClient* c = clockwork_embed_client(h);
    REQUIRE(c != nullptr);

    uint32_t m[8] = {};
    const auto metric = [&](uint32_t i) {
        clockwork_client_metrics(c, m, 8);
        return m[i];
    };
    // Slot 1 is messages_processed, slot 0 the process count — the same two the
    // Rust test reads (shared_memory.h's metric order).

    // Everything below needs the device ticking: the ingress drain runs on the
    // audio thread. The fake system's device ticks on a thread of its own, so
    // wait for it to start, up to a bound only a device that never ticks
    // reaches. (Until 29 Nov 2026 this gave up after 2 s, warned and skipped
    // the case, a stance from before it ran on the fake system.)
    uint32_t ticksBefore = metric(0);
    for (const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
         metric(0) == ticksBefore && std::chrono::steady_clock::now() < until;)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    {
        INFO("the fake system's device never ticked");
        REQUIRE(metric(0) != ticksBefore);
    }
    ticksBefore = metric(0);
    const uint32_t procBefore = metric(1);

    const auto ping = osc_test::message("/dummy/ping");
    REQUIRE(clockwork_client_send(c, ping.ptr(), ping.size(), 0x5a5a) == CLOCKWORK_OK);

    bool pong = false;
    for (int i = 0; i < 300 && !pong; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ClockworkClientMessage msg[8];
        const uint32_t n = clockwork_client_poll(c, msg, 8);
        for (uint32_t k = 0; k < n; ++k)
            if (osc_test::parseAddress(msg[k].bytes, msg[k].length) == "/dummy/pong") pong = true;
    }
    const uint32_t ticksAfter = metric(0);
    const uint32_t procAfter  = metric(1);

    UNSCOPED_INFO("ticks " << ticksBefore << " -> " << ticksAfter
                  << " (callback " << (ticksAfter > ticksBefore ? "running" : "STOPPED")
                  << "); messages_processed " << procBefore << " -> " << procAfter
                  << " (ingress drain " << (procAfter > procBefore ? "consuming" : "SAW NOTHING")
                  << "). A send that returned OK with the drain seeing nothing means the "
                     "write and the read are not addressing the same ring.");
    CHECK(procAfter > procBefore);   // the engine saw the ping at all
    CHECK(pong);                     // and answered it
    clockwork_embed_close(h);
}
