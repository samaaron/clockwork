// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_rate_skew_recovery.cpp — the rate-skew watchdog against a device that
 * keeps time at a rate other than the one it reports.
 *
 * A device can report 48000 Hz to the OS and deliver ~44,100 frames a
 * second. The watchdog measures the ratio (0.919x); a recovery that only
 * reopens the device at the same 48000 reproduces the condition that
 * triggered it, and repeats every ten seconds, each swap stopping the
 * client's jobs. RateSkewPolicy bounds it: at most N recoveries, the last
 * of which requests the measured rate, and no further swaps if the device
 * skews at that rate too. The engine keeps playing.
 *
 * The fake device lies the same way (FakeDeviceSpec::deliveredRate), and
 * the case keeps the clock: the device delivers exactly the frames due by it
 * and the watchdog measures against it (fake_audio::runWatchdogUntil), so
 * every window reads the device's true ratio whatever the machine is doing,
 * and a session of many minutes plays out the same way every run, in a
 * moment.
 */
#include <catch2/catch_test_macros.hpp>
#include "EngineFixture.h"
#include "FakeAudioDevice.h"
#include <mutex>
#include <string>
#include <vector>

using fake_audio::fakeEngineConfig;
using fake_audio::makeSimpleSystem;
using fake_audio::runWatchdogFor;
using fake_audio::runWatchdogUntil;

namespace {

ClockworkEngine::Config lyingDeviceConfig(std::shared_ptr<fake_audio::FakeSystem> sys) {
    auto cfg = fakeEngineConfig(sys, "Fake Speakers");
    cfg.callbackWatchdog           = true;
    cfg.watchdogPollMs             = 50;
    cfg.watchdogStallMs            = 1000;   // not the subject: keep liveness quiet
    cfg.watchdogRateWindowMs       = 300;
    cfg.watchdogRateTolerance      = 0.05;
    cfg.watchdogRateBadWindows     = 2;
    cfg.watchdogRateMaxRecoveries  = 3;
    cfg.watchdogRecoveryCooldownMs = 200;
    cfg.watchdogClockMs            = [sys] { return sys->nowMs(); };
    // Drain the egress on a host thread, as SuperSonic's host does. With the
    // engine's own gateway the control pass runs once per audio block, so a
    // line logged just before a cold swap — every watchdog line, the user's
    // notice — is still in the ring when the swap rebuilds the arena, and is
    // lost with it. The assertions below on what was logged need the lines.
    cfg.hostDrivesControl          = true;
    return cfg;
}

// Every swap the engine performs, in order, as the recovery reported it.
struct SwapLog {
    std::mutex mu;
    std::vector<SwapResult> swaps;
    size_t count() { std::lock_guard<std::mutex> lk(mu); return swaps.size(); }
    SwapResult last() { std::lock_guard<std::mutex> lk(mu); return swaps.back(); }
};

constexpr int kPollMs = 50;   // lyingDeviceConfig's watchdogPollMs

int sessionRate(EngineFixture& fix) {
    return static_cast<int>(fix.engine().currentDevice().activeSampleRate);
}

// Every line logged so far has reached the fixture: the reply comes back
// through the same ring, after them.
void flushLog(EngineFixture& fix) {
    fix.send(osc_test::message(CLOCKWORK_SYS("clock/tempo/get"), int32_t{1}));
    OscReply r;
    REQUIRE(fix.waitForReply(CLOCKWORK_SYS("clock/tempo.reply"), r, 30000));
}

std::vector<osc_test::ParsedReply> said(EngineFixture& fix, const std::string& address) {
    std::vector<osc_test::ParsedReply> out;
    for (auto& r : fix.allReplies())
        if (r.address == address) out.push_back(r.parsed());
    return out;
}

} // namespace

TEST_CASE("RateSkew: a device that reports 48k and delivers 44.1k is recovered at "
          "most N times, ends at the measured rate, and keeps playing",
          "[RateSkew][Watchdog]") {
    auto sys = makeSimpleSystem();
    sys->at("Fake Speakers").deliveredRate = 44100.0;   // reports 48000, ticks at 44100
    EngineFixture fix(lyingDeviceConfig(sys));

    SwapLog log;
    fix.engine().onSwapEvent = [&](const std::string& event, const SwapResult& r) {
        if (event.rfind("swap:", 0) == 0 || event.find("recover") != std::string::npos) {
            std::lock_guard<std::mutex> lk(log.mu);
            log.swaps.push_back(r);
        }
    };

    REQUIRE(sessionRate(fix) == 48000);
    sys->useVirtualTime();

    // Three recoveries: two plain reopens, then the adopt. Each needs two bad
    // 300 ms windows plus the cooldown. The adopt lands the session on the
    // rate the device actually keeps time at — which it advertises, so the
    // request snaps to it exactly.
    REQUIRE(runWatchdogUntil(fix.engine(), *sys, kPollMs, 15000, [&] {
        return fix.engine().rateSkewRecoveryCount() >= 3 && sessionRate(fix) == 44100;
    }));

    // From here the device is honest against its new nominal rate: no further
    // recoveries. Several verdict periods prove the storm is over.
    REQUIRE(runWatchdogFor(fix.engine(), *sys, kPollMs, 2500));
    sys->useWallTime();   // the measuring is done; requests need the audio thread
    flushLog(fix);
    INFO(fix.debugMessagesDump());
    CHECK(fix.engine().rateSkewRecoveryCount() == 3);

    // The user hears about it exactly once, by device name with both rates;
    // the detections themselves stay in the log as the record of why.
    const auto lines = fix.debugMessages();
    auto count = [&](const char* needle) {
        int n = 0;
        for (auto& l : lines) if (l.find(needle) != std::string::npos) ++n;
        return n;
    };
    CHECK(count("'Fake Speakers' reports 48000 Hz but is delivering ~") == 1);
    CHECK(count("rate skew detected") >= 1);
    CHECK(count("requesting the measured rate") == 1);
    CHECK(sessionRate(fix) == 44100);

    // Still playing, still answering.
    CHECK(fix.engine().engineState() == EngineState::Running);
    CHECK(fix.engine().audioSource() == ClockworkEngine::AudioSource::RealCallback);
    OscReply r;
    fix.send(osc_test::message("/dummy/ping"));
    REQUIRE(fix.waitForReply("/dummy/pong", r, 2000));
}

TEST_CASE("RateSkew: a device someone else takes to their rate while it plays is "
          "adopted when its driver reports the change, with no watchdog verdict",
          "[RateSkew][Watchdog][held]") {
    // Another app (a loopback driver's pass-through) can set the rate of a
    // device the engine is playing on. CoreAudio shares one device between
    // its clients and the last request wins. The driver reports the change:
    // the engine counts the device's blocks against the clock, finds them
    // coming at the reported rate, and opens the device again at it. It
    // does not wait for the watchdog's ten seconds of measuring, and it does
    // not reopen at its own rate first to try to win the device back.
    auto sys = makeSimpleSystem();
    auto& speakers = sys->at("Fake Speakers");
    EngineFixture fix(lyingDeviceConfig(sys));
    REQUIRE(sessionRate(fix) == 48000);

    speakers.heldRate = 44100.0;                   // taken to 44.1k elsewhere
    REQUIRE(sys->reportOpenDeviceChanged());       // as the driver reports it
    REQUIRE(fix.pollUntil([&] { return sessionRate(fix) == 44100; }));
    flushLog(fix);
    INFO(fix.debugMessagesDump());

    CHECK(fix.engine().rateSkewRecoveryCount() == 0);
    const auto lines = fix.debugMessages();
    auto count = [&](const char* needle) {
        int n = 0;
        for (auto& l : lines) if (l.find(needle) != std::string::npos) ++n;
        return n;
    };
    // Said once, naming the device and the rate it is held at.
    CHECK(count("'Fake Speakers' is run at 44100 Hz") == 1);
    CHECK(count("but is delivering ~") == 0);
    CHECK(fix.engine().engineState() == EngineState::Running);
    OscReply r;
    fix.send(osc_test::message("/dummy/ping"));
    REQUIRE(fix.waitForReply("/dummy/pong", r, 2000));
}

TEST_CASE("RateSkew: a device held at another rate when the engine boots on it is "
          "never played at the wrong rate",
          "[RateSkew][Watchdog][held]") {
    // The rate a device runs at is settled before anything is heard through
    // it. The engine opens it at its own rate, and while it is still silent
    // counts the blocks the device asks for against the clock: a device held
    // at another rate asks at that rate, and its driver reports it. The
    // engine takes the device's rate there and then, with no watchdog
    // verdict and no seconds of sound at the wrong speed and pitch.
    auto sys = makeSimpleSystem();
    sys->at("Fake Speakers").heldRate = 44100.0;   // the engine asks for 48k
    EngineFixture fix(lyingDeviceConfig(sys));
    flushLog(fix);
    INFO(fix.debugMessagesDump());

    // (What the engine says of it at boot goes out before a client is there
    // to hear: the switch case below holds the wording.)
    CHECK(sessionRate(fix) == 44100);
    CHECK(fix.engine().rateSkewRecoveryCount() == 0);
    CHECK(fix.engine().engineState() == EngineState::Running);
    OscReply r;
    fix.send(osc_test::message("/dummy/ping"));
    REQUIRE(fix.waitForReply("/dummy/pong", r, 2000));
}

TEST_CASE("RateSkew: a held device's rate is found at boot though its thread is held up "
          "and its late blocks come all at once",
          "[RateSkew][Watchdog][held]") {
    // On a busy machine the fake device's thread wakes late and delivers what
    // it owes in a burst. Fourteen blocks in no time, of the 125 counted,
    // make 44.1k look like more than 48k by the wall clock.
    auto sys = makeSimpleSystem();
    auto& speakers = sys->at("Fake Speakers");
    speakers.heldRate = 44100.0;
    speakers.heldUpAfter = 40;
    speakers.heldUpFor = 14;
    EngineFixture fix(lyingDeviceConfig(sys));
    CHECK(sessionRate(fix) == 44100);
    CHECK(fix.engine().rateSkewRecoveryCount() == 0);
}

TEST_CASE("RateSkew: a device held at another rate when the engine is switched to it "
          "is never played at the wrong rate",
          "[RateSkew][Watchdog][held]") {
    auto sys = makeSimpleSystem();
    sys->at("Fake Interface").heldRate = 44100.0;
    EngineFixture fix(lyingDeviceConfig(sys));
    REQUIRE(sessionRate(fix) == 48000);            // honest speakers

    const SwapResult swap = fix.engine().switchDevice("Fake Interface", 0);
    flushLog(fix);
    INFO(fix.debugMessagesDump());

    CHECK(swap.success);
    CHECK(swap.sampleRate == 44100.0);             // what the caller is told is where it ended up
    CHECK(sessionRate(fix) == 44100);
    CHECK(fix.engine().currentDevice().name == "Fake Interface");
    CHECK(fix.engine().rateSkewRecoveryCount() == 0);
    int said = 0;
    for (auto& l : fix.debugMessages())
        if (l.find("'Fake Interface' is run at 44100 Hz") != std::string::npos) ++said;
    CHECK(said == 1);
    CHECK(fix.engine().engineState() == EngineState::Running);
}

TEST_CASE("RateSkew: asked again at once for the rate a device has just refused, the "
          "engine does not open it again; asked later, it tries",
          "[RateSkew][Watchdog][held]") {
    // A client restoring its saved rate as the engine comes up asks for the
    // very rate the device has just refused. Opening the device twice more
    // (at that rate, then back) ends where things stand and delays the first
    // sound. Asked once the memory of the refusal has lapsed, it is a real
    // attempt: whoever held the device may have let it go.
    auto sys = makeSimpleSystem();
    auto& held = sys->at("Fake Interface");
    held.heldRate = 44100.0;
    EngineFixture fix(lyingDeviceConfig(sys));
    REQUIRE(fix.engine().switchDevice("Fake Interface", 0).success);
    REQUIRE(sessionRate(fix) == 44100);

    // How often the engine has opened a device, by its own account.
    auto opened = [&] {
        flushLog(fix);
        int n = 0;
        for (auto& l : fix.debugMessages())
            if (l.find("[device-setup] opening:") != std::string::npos) ++n;
        return n;
    };
    const int before = opened();
    REQUIRE(before > 0);                           // the count sees opens at all
    const SwapResult again = fix.engine().switchDevice("Fake Interface", 48000);
    CHECK(again.success);
    CHECK(again.sampleRate == 44100.0);
    CHECK(opened() == before);
    CHECK(sessionRate(fix) == 44100);

    held.heldRate = 0.0;                           // let go
    sys->useVirtualTime();
    REQUIRE(runWatchdogFor(fix.engine(), *sys, kPollMs, 11000));
    sys->useWallTime();
    const SwapResult later = fix.engine().switchDevice("Fake Interface", 48000);
    INFO(fix.debugMessagesDump());
    CHECK(later.success);
    CHECK(opened() > before);
    CHECK(sessionRate(fix) == 48000);
}

TEST_CASE("RateSkew: a device that skews at the measured rate too gets no further "
          "recoveries this session", "[RateSkew][Watchdog]") {
    auto sys = makeSimpleSystem();
    // Delivers 40k whatever it is opened at: nothing it advertises is true.
    sys->at("Fake Speakers").deliveredRate = 40000.0;
    EngineFixture fix(lyingDeviceConfig(sys));

    sys->useVirtualTime();
    // Two reopens, one adopt (44100, the nearest advertised to 40000)...
    REQUIRE(runWatchdogUntil(fix.engine(), *sys, kPollMs, 15000, [&] {
        return fix.engine().rateSkewRecoveryCount() >= 3 && sessionRate(fix) == 44100;
    }));

    // ...and at 44100 it still skews (0.907x). The policy gives up: the
    // count freezes, the engine keeps playing at the adopted rate.
    REQUIRE(runWatchdogFor(fix.engine(), *sys, kPollMs, 3000));
    sys->useWallTime();   // the measuring is done; requests need the audio thread
    INFO(fix.debugMessagesDump());
    CHECK(fix.engine().rateSkewRecoveryCount() == 3);
    CHECK(fix.engine().engineState() == EngineState::Running);
    CHECK(fix.engine().audioSource() == ClockworkEngine::AudioSource::RealCallback);
    OscReply r;
    fix.send(osc_test::message("/dummy/ping"));
    REQUIRE(fix.waitForReply("/dummy/pong", r, 2000));
}

TEST_CASE("RateSkew: an honest device is never recovered", "[RateSkew][Watchdog]") {
    auto sys = makeSimpleSystem();
    EngineFixture fix(lyingDeviceConfig(sys));
    sys->useVirtualTime();
    REQUIRE(runWatchdogFor(fix.engine(), *sys, kPollMs, 1500));   // five windows, once Live
    CHECK(fix.engine().rateSkewRecoveryCount() == 0);
    CHECK(sessionRate(fix) == 48000);
}

TEST_CASE("RateSkew: a device racing at nearly five times its rate is recovered, and "
          "the engine keeps playing", "[RateSkew][Watchdog]") {
    // The other way round: a driver's timer free-running fast, so every
    // scheduled note comes early.
    auto sys = makeSimpleSystem();
    sys->at("Fake Speakers").deliveredRate = 230400.0;   // 4.8x its 48000
    EngineFixture fix(lyingDeviceConfig(sys));
    subscribe(fix);

    sys->useVirtualTime();
    const bool recovered = runWatchdogUntil(fix.engine(), *sys, kPollMs, 15000, [&] {
        for (auto& r : said(fix, CLOCKWORK_SYS("devices/reopen.done")))
            if (r.argInt(0) == 1) return true;
        return false;
    });
    INFO(fix.debugMessagesDump());
    REQUIRE(recovered);

    // Nothing it advertises is true either, so the engine gives up asking and
    // plays on at the nearest rate it has.
    REQUIRE(runWatchdogFor(fix.engine(), *sys, kPollMs, 3000));
    sys->useWallTime();
    CHECK(fix.engine().engineState() == EngineState::Running);
    OscReply r;
    fix.send(osc_test::message("/dummy/ping"));
    REQUIRE(fix.waitForReply("/dummy/pong", r, 2000));
}

TEST_CASE("RateSkew: the user changing the session's rate is not mistaken for a "
          "device keeping the wrong time", "[RateSkew][Watchdog]") {
    // The frames delivered at 48k, measured against 44.1k, would read as a
    // device running 9% fast.
    auto sys = makeSimpleSystem();                 // honest
    EngineFixture fix(lyingDeviceConfig(sys));
    subscribe(fix);

    sys->useVirtualTime();
    REQUIRE(runWatchdogFor(fix.engine(), *sys, kPollMs, 1000));   // measuring it
    sys->useWallTime();                            // a switch waits for the device's ticks
    REQUIRE(switchWhenFree(fix, "", 44100.0).success);
    sys->useVirtualTime();
    REQUIRE(runWatchdogFor(fix.engine(), *sys, kPollMs, 1500));
    sys->useWallTime();

    flushLog(fix);
    INFO(fix.debugMessagesDump());
    CHECK(said(fix, CLOCKWORK_SYS("devices/reopen.done")).empty());
    const auto rebuilt = said(fix, CLOCKWORK_SYS("setup"));
    REQUIRE(rebuilt.size() == 1);                  // the switch's own
    CHECK(rebuilt.front().argInt(0) == 44100);
    CHECK(sessionRate(fix) == 44100);
}
