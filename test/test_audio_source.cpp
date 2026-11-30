// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_audio_source.cpp — what renders the engine's blocks, as its clients
 * are told it: /clockwork/audio/source <source>, one of "device", "timer"
 * (headless), "requests" (the manual pump) and "none" (no device could be
 * opened, so nothing renders until one appears).
 *
 * A client needs it for two things. A wait for a reply means nothing while
 * nothing renders: the guest answers only as blocks are rendered, so a client
 * counts its waits only while something does. And the person at the machine
 * is told that nothing will sound until they connect a device.
 *
 * A client that registers (/clockwork/notify) is told the source as the last
 * part of its snapshot, and every client is told each change once it is over:
 * a switch passes through no source at all on its way from one device to the
 * next, and saying so would tell a client that nothing renders for the length
 * of every switch.
 *
 * The machines are fake ones (FakeAudioDevice.h): nothing on the machine
 * running the case is opened.
 */
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include "DeviceInvariants.h"
#include "EngineFixture.h"
#include "FakeAudioDevice.h"
#include "FakePacer.h"
#include <memory>
#include <string>

using fake_audio::fakeEngineConfig;
using fake_audio::makeSimpleSystem;

namespace {

// A machine with every device unplugged.
std::shared_ptr<fake_audio::FakeSystem> machineWithNothingPluggedIn() {
    auto sys = makeSimpleSystem();
    for (auto& d : sys->types[0].devices) d->hidden = true;
    return sys;
}

// Registers, as a client does, and returns what the snapshot said renders the
// blocks.
std::string registerAndHear(EngineFixture& fix) {
    fix.send(osc_test::message(CLOCKWORK_SYS("notify")));
    REQUIRE(fix.pollUntil([&] { return !lastAudioSource(fix).empty(); }));
    return lastAudioSource(fix);
}

// Everything the engine has told the case so far has reached it. A notice
// reaches the case through the egress ring a moment after the engine sends
// it, so the case asks a question the device lane answers, on that same ring,
// once its work before is done: the answer comes after every notice sent
// before it.
void heardAllSoFar(EngineFixture& fix) {
    const auto answers = [&] {
        int n = 0;
        for (const auto& r : fix.allReplies())
            if (r.address == CLOCKWORK_SYS("devices/current.reply")) ++n;
        return n;
    };
    const int before = answers();
    fix.send(osc_test::message(CLOCKWORK_SYS("devices/current")));
    REQUIRE(fix.pollUntil([&] { return answers() > before; }));
}

osc_test::Packet switchTo(const char* output) {
    osc_test::Builder b;
    b.begin(CLOCKWORK_SYS("devices/switch"))
        << output << 0.0f << static_cast<osc::int32>(0) << "";
    return b.end();
}

}  // namespace

TEST_CASE("AudioSource: a client that registers while the engine plays on a "
          "device is told the device renders the blocks", "[AudioSource]") {
    auto sys = makeSimpleSystem();
    EngineFixture fix(fakeEngineConfig(sys, "Fake Speakers"));
    REQUIRE(fix.engine().currentDevice().name == "Fake Speakers");
    CHECK(registerAndHear(fix) == "device");
}

TEST_CASE("AudioSource: a client that registers with a headless engine is told "
          "a timer renders the blocks", "[AudioSource]") {
    // The headless driver, on the case's clock (FakePacer.h).
    auto pacer = std::make_shared<FakePacer>();
    auto cfg = EngineFixture::driverConfig();
    cfg.headlessPacer = pacer;
    EngineFixture fix(cfg);
    pacer->hold();
    REQUIRE(pacer->settle());
    CHECK(registerAndHear(fix) == "timer");
}

// The fixture's own engine renders only the blocks the case pumps
// (EngineFixture::pumpByDefault), headless or not.
TEST_CASE("AudioSource: a client that registers with an engine that renders on "
          "request is told only requests render the blocks", "[AudioSource]") {
    const bool headless = GENERATE(true, false);
    CAPTURE(headless);
    auto cfg = EngineFixture::defaultConfig();
    cfg.manualAudioPump = true;
    cfg.headless = headless;
    EngineFixture fix(cfg);
    CHECK(registerAndHear(fix) == "requests");
}

TEST_CASE("AudioSource: a client that registers while the engine waits for a "
          "device is told nothing renders the blocks", "[AudioSource]") {
    auto sys = machineWithNothingPluggedIn();
    EngineFixture fix(fakeEngineConfig(sys, ""));
    REQUIRE(fix.engine().waitingForAudioDevice());
    CHECK(registerAndHear(fix) == "none");
}

TEST_CASE("AudioSource: a device plugged in while the engine waits: its clients "
          "are told, once, that the device renders the blocks", "[AudioSource]") {
    auto sys = machineWithNothingPluggedIn();
    EngineFixture fix(fakeEngineConfig(sys, ""));       // system mode
    subscribe(fix);

    sys->at("Fake Speakers").hidden = false;            // plugged in
    REQUIRE(sys->reportListChanged());
    checkPlayingOn(fix, "Fake Speakers");
    heardAllSoFar(fix);
    INFO(fix.debugMessagesDump());
    CHECK(lastAudioSource(fix) == "device");
    CHECK(audioSourcesTold(fix) == 1);
}

TEST_CASE("AudioSource: the last output unplugged: its clients are told nothing "
          "renders the blocks, and told the device does when it is back",
          "[AudioSource]") {
    auto sys = makeSimpleSystem();
    EngineFixture fix(fakeEngineConfig(sys, ""));       // system mode, on the default
    REQUIRE(fix.engine().currentDevice().name == "Fake Speakers");
    subscribe(fix);

    for (auto& d : sys->types[0].devices) d->hidden = true;   // all unplugged
    REQUIRE(sys->reportListChanged());
    REQUIRE(fix.pollUntil([&] { return fix.engine().waitingForAudioDevice(); }));
    heardAllSoFar(fix);
    INFO(fix.debugMessagesDump());
    CHECK(lastAudioSource(fix) == "none");

    sys->at("Fake Speakers").hidden = false;            // back
    REQUIRE(sys->reportListChanged());
    checkPlayingOn(fix, "Fake Speakers");
    heardAllSoFar(fix);
    CHECK(lastAudioSource(fix) == "device");
    CHECK(audioSourcesTold(fix) == 2);
}

TEST_CASE("AudioSource: a switch from one device to another tells the clients "
          "nothing about what renders the blocks", "[AudioSource]") {
    auto sys = makeSimpleSystem();
    EngineFixture fix(fakeEngineConfig(sys, "Fake Speakers"));
    subscribe(fix);

    fix.send(switchTo("Fake Interface"));
    checkPlayingOn(fix, "Fake Interface");
    heardAllSoFar(fix);
    INFO(fix.debugMessagesDump());
    CHECK(audioSourcesTold(fix) == 0);
}
