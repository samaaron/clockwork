// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_audio_source.cpp — tests for /clockwork/audio/source <source>.
 *
 * <source> is "device" (an audio device is rendering), "timer" (headless),
 * "requests" (Config::manualAudioPump: blocks are rendered only when asked
 * for) or "none" (no device could be opened, so nothing is rendering until
 * one is connected).
 *
 * Clients use it for two things. The guest replies only while blocks are
 * being rendered, so a client should count time towards a reply timeout only
 * while the source is "device" or "timer". And the client can tell the user
 * that nothing will play until they connect a device.
 *
 * A client that registers with /clockwork/notify receives the source as the
 * last message of its snapshot. All registered clients receive a new message
 * each time the source changes, sent once the change has finished. A switch
 * between two devices is "none" for a moment, and no message is sent for
 * that.
 *
 * The devices are fake (FakeAudioDevice.h): no real device is opened.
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

// A fake system with every device unplugged.
std::shared_ptr<fake_audio::FakeSystem> machineWithNothingPluggedIn() {
    auto sys = makeSimpleSystem();
    for (auto& d : sys->types[0].devices) d->hidden = true;
    return sys;
}

// Sends /clockwork/notify and returns the source from the snapshot.
std::string registerAndReadSource(EngineFixture& fix) {
    fix.send(osc_test::message(CLOCKWORK_SYS("notify")));
    REQUIRE(fix.pollUntil([&] { return !lastAudioSource(fix).empty(); }));
    return lastAudioSource(fix);
}

// Waits until every message the engine has sent so far has arrived.
// Broadcasts reach the case through the egress ring a little after the
// engine sends them. devices/current is answered on the device lane, after
// the lane's earlier work, and its reply goes through the same ring, so once
// the reply arrives every earlier message has arrived too.
void waitForEarlierMessages(EngineFixture& fix) {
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

TEST_CASE("AudioSource: the snapshot says device when the engine is playing on a device",
          "[AudioSource]") {
    auto sys = makeSimpleSystem();
    EngineFixture fix(fakeEngineConfig(sys, "Fake Speakers"));
    REQUIRE(fix.engine().currentDevice().name == "Fake Speakers");
    CHECK(registerAndReadSource(fix) == "device");
}

TEST_CASE("AudioSource: the snapshot says timer when the engine is headless", "[AudioSource]") {
    // The headless driver, on the test's clock (FakePacer.h).
    auto pacer = std::make_shared<FakePacer>();
    auto cfg = EngineFixture::driverConfig();
    cfg.headlessPacer = pacer;
    EngineFixture fix(cfg);
    pacer->hold();
    REQUIRE(pacer->settle());
    CHECK(registerAndReadSource(fix) == "timer");
}

// The fixture's engine renders only the blocks the test pumps
// (EngineFixture::pumpByDefault), whether or not it is headless.
TEST_CASE("AudioSource: the snapshot says requests when manualAudioPump is set", "[AudioSource]") {
    const bool headless = GENERATE(true, false);
    CAPTURE(headless);
    auto cfg = EngineFixture::defaultConfig();
    cfg.manualAudioPump = true;
    cfg.headless = headless;
    EngineFixture fix(cfg);
    CHECK(registerAndReadSource(fix) == "requests");
}

TEST_CASE("AudioSource: the snapshot says none when the engine is waiting for a device",
          "[AudioSource]") {
    auto sys = machineWithNothingPluggedIn();
    EngineFixture fix(fakeEngineConfig(sys, ""));
    REQUIRE(fix.engine().waitingForAudioDevice());
    CHECK(registerAndReadSource(fix) == "none");
}

TEST_CASE("AudioSource: plugging in a device while the engine waits sends device, once",
          "[AudioSource]") {
    auto sys = machineWithNothingPluggedIn();
    EngineFixture fix(fakeEngineConfig(sys, ""));       // system mode
    subscribe(fix);

    sys->at("Fake Speakers").hidden = false;            // plugged in
    REQUIRE(sys->reportListChanged());
    checkPlayingOn(fix, "Fake Speakers");
    waitForEarlierMessages(fix);
    INFO(fix.debugMessagesDump());
    CHECK(lastAudioSource(fix) == "device");
    CHECK(audioSourceMessageCount(fix) == 1);
}

TEST_CASE("AudioSource: unplugging the last output sends none, and plugging it back in sends device",
          "[AudioSource]") {
    auto sys = makeSimpleSystem();
    EngineFixture fix(fakeEngineConfig(sys, ""));       // system mode, on the default
    REQUIRE(fix.engine().currentDevice().name == "Fake Speakers");
    subscribe(fix);

    for (auto& d : sys->types[0].devices) d->hidden = true;   // all unplugged
    REQUIRE(sys->reportListChanged());
    REQUIRE(fix.pollUntil([&] { return fix.engine().waitingForAudioDevice(); }));
    waitForEarlierMessages(fix);
    INFO(fix.debugMessagesDump());
    CHECK(lastAudioSource(fix) == "none");

    sys->at("Fake Speakers").hidden = false;            // plugged back in
    REQUIRE(sys->reportListChanged());
    checkPlayingOn(fix, "Fake Speakers");
    waitForEarlierMessages(fix);
    CHECK(lastAudioSource(fix) == "device");
    CHECK(audioSourceMessageCount(fix) == 2);
}

TEST_CASE("AudioSource: switching from one device to another sends no audio/source message",
          "[AudioSource]") {
    auto sys = makeSimpleSystem();
    EngineFixture fix(fakeEngineConfig(sys, "Fake Speakers"));
    subscribe(fix);

    fix.send(switchTo("Fake Interface"));
    checkPlayingOn(fix, "Fake Interface");
    waitForEarlierMessages(fix);
    INFO(fix.debugMessagesDump());
    CHECK(audioSourceMessageCount(fix) == 0);
}
