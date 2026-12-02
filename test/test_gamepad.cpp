// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_gamepad.cpp — the /gamepad/ subsystem routed through the engine ingress
 * (sendOSC -> ingest -> GamepadControl -> Rust clockwork_gamepad subsystem -> egress).
 *
 * No controller hardware required: these pin that /gamepad commands reach the
 * subsystem and that its replies/pushes come back through the egress, that
 * subscription pushes a devices snapshot, and that the rumble/enable paths are
 * robust with no pads connected (the device list is typically empty on a
 * headless CI box — and stays empty if the platform backend can't start at
 * all, e.g. without HID permissions, which must not break the OSC surface).
 */
#include <catch2/catch_test_macros.hpp>

#include "EngineFixture.h"
#include "GamepadCases.h"
#include "OscTestUtils.h"

#ifdef CLOCKWORK_GAMEPAD

TEST_CASE("/clockwork/gamepad/devices/list replies through the engine", "[gamepad]") {
    EngineFixture fx;
    fx.clearReplies();
    fx.send(osc_test::message("/clockwork/gamepad/devices/list"));

    OscReply r;
    REQUIRE(fx.waitForReply("/clockwork/gamepad/devices.reply", r));
    // First arg is the pad count: ≥ 0 even with no controllers attached.
    CHECK(r.parsed().argInt(0) >= 0);
}

TEST_CASE("/clockwork/gamepad/notify/subscribe pushes a devices snapshot", "[gamepad]") {
    EngineFixture fx;
    fx.clearReplies();
    fx.send(osc_test::message("/clockwork/gamepad/notify/subscribe"));

    OscReply r;
    CHECK(fx.waitForReply("/clockwork/gamepad/devices.reply", r));

    // And again when it asks again: a client whose acknowledgement was lost,
    // or that came back, is told what is there as the first time
    // (test_embed_gamepad.cpp holds an attached engine to the same).
    fx.clearReplies();
    fx.send(osc_test::message("/clockwork/gamepad/notify/subscribe"));
    CHECK(fx.waitForReply("/clockwork/gamepad/devices.reply", r));
}

TEST_CASE("/clockwork/gamepad/refresh broadcasts a devices update", "[gamepad]") {
    EngineFixture fx;
    // A subscriber is needed for the broadcast to have an in-process audience.
    fx.send(osc_test::message("/clockwork/gamepad/notify/subscribe"));
    fx.clearReplies();
    fx.send(osc_test::message("/clockwork/gamepad/refresh"));

    OscReply r;
    CHECK(fx.waitForReply("/clockwork/gamepad/devices", r));
}

TEST_CASE("/gamepad rumble + enable dispatch is robust with no pads", "[gamepad]") {
    EngineFixture fx;

    // None of these have a connected target, so they are no-ops — but must not
    // crash the subsystem or the engine.
    osc_test::Builder rumble;
    rumble.begin("/clockwork/gamepad/out/rumble")
        << "*" << 1.0f << 0.5f << static_cast<osc::int32>(100);
    fx.send(rumble.end());

    fx.send(osc_test::message("/clockwork/gamepad/out/rumble_stop", "*"));

    osc_test::Builder disable;
    disable.begin("/clockwork/gamepad/enable") << "*" << static_cast<osc::int32>(0);
    fx.send(disable.end());

    osc_test::Builder enable;
    enable.begin("/clockwork/gamepad/enable") << "*" << static_cast<osc::int32>(1);
    fx.send(enable.end());

    // The engine is still alive and serving /gamepad afterwards.
    fx.clearReplies();
    fx.send(osc_test::message("/clockwork/gamepad/devices/list"));
    OscReply r;
    CHECK(fx.waitForReply("/clockwork/gamepad/devices.reply", r));
}

// ── A pad, end to end ───────────────────────────────────────────────────────
// The cases every kind of engine is held to (GamepadCases.h), on a booted
// one: its own threads answer, so each step waits on what it is to hear.

namespace {

struct BootedClient : gamepad_cases::Client {
    EngineFixture& fx;
    explicit BootedClient(EngineFixture& f) : fx(f) { fx.clearReplies(); }
    void send(const osc_test::Packet& packet) override { fx.send(packet); }
    gamepad_cases::Heard heardUntil(const std::function<bool(const gamepad_cases::Heard&)>& enough) override {
        const auto gather = [this] {
            gamepad_cases::Heard all;
            for (const auto& reply : fx.allReplies()) all.push_back(reply.parsed());
            return all;
        };
        fx.pollUntil([&] { return enough(gather()); });
        gamepad_cases::Heard all = gather();
        fx.clearReplies();
        return all;
    }
};

} // namespace

TEST_CASE("gamepad: a client is told a pad arriving, each thing it does with its moment, and its leaving",
          "[gamepad][scripted]") {
    EngineFixture fx;
    BootedClient client(fx);
    gamepad_cases::aPadIsToldAsItArrivesPlaysAndLeaves(client, "scripted_booted_plays");
}

TEST_CASE("gamepad: a pad its client muted is not heard until it is unmuted", "[gamepad][scripted]") {
    EngineFixture fx;
    BootedClient client(fx);
    gamepad_cases::aMutedPadIsNotHeardUntilItIsUnmuted(client, "scripted_booted_muted", "scripted_booted_heard");
}

TEST_CASE("gamepad: a client that has not asked is told nothing of a pad", "[gamepad][scripted]") {
    EngineFixture fx;
    BootedClient client(fx);
    gamepad_cases::aClientThatHasNotAskedIsToldNothing(client, "scripted_booted_unasked");
}

#endif // CLOCKWORK_GAMEPAD
