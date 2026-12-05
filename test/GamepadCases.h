// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * GamepadCases.h — what a client is told of a game controller, held to every
 * kind of engine.
 *
 * A booted engine (test_gamepad.cpp) and one its host ticks
 * (test_embed_gamepad.cpp) are told of a pad by the same code and tell their
 * client the same things. These are the cases both are held to, written once:
 * each takes a Client, which is all a case needs of an engine, and each test
 * file supplies its own.
 *
 * The pad is scripted (clockwork_gamepad.h): the case says what it does and
 * when. No hardware, and no clock but the moments given here. A pad that is
 * really plugged in is ignored: every case reads only its own pad's handle.
 */
#pragma once

#include <catch2/catch_test_macros.hpp>
#include "OscTestUtils.h"
#include "clockwork_gamepad.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace gamepad_cases {

using Heard = std::vector<osc_test::ParsedReply>;

// An engine and its client, as far as a case needs them.
struct Client {
    virtual ~Client() = default;
    virtual void send(const osc_test::Packet& packet) = 0;
    // What the client has been told since it was last asked, gathered until
    // `enough` is true of it. The engine is given what its kind needs for
    // that (a booted one is waited on; an attached one is rendered and
    // passed). When its patience ends first, what there was: the case's own
    // checks then say what is missing.
    virtual Heard heardUntil(const std::function<bool(const Heard&)>& enough) = 0;
};

// Moments, as OSC timetags: any will do, so long as each is told apart.
constexpr uint64_t kMoment = 0xE8000000'00000000ull;

// A scripted pad, which leaves when the case is done with it.
struct Pad {
    const std::string handle;
    const uint32_t id;
    // `handle` is a name that is already an OSC-safe handle, and no other pad's.
    explicit Pad(const char* name) : handle(name), id(clockwork_gamepad_scripted_arrive(name)) { REQUIRE(id != 0u); }
    ~Pad() { clockwork_gamepad_scripted_leave(id, kMoment); }
    Pad(const Pad&) = delete;
    Pad& operator=(const Pad&) = delete;
    void button(uint32_t button, bool pressed, uint64_t when) const {
        clockwork_gamepad_scripted_button(id, button, pressed ? 1 : 0, pressed ? 1.0f : 0.0f, when);
    }
    void axis(uint32_t axis, float value, uint64_t when) const { clockwork_gamepad_scripted_axis(id, axis, value, when); }
    void leave(uint64_t when) const { clockwork_gamepad_scripted_leave(id, when); }
};

// The canonical names of the elements the cases use (rust/clockwork-gamepad/src/state.rs).
constexpr uint32_t kSouth = 0, kEast = 1, kWest = 2;
constexpr uint32_t kLeftX = 0;

inline std::string addresses(const Heard& all) {
    std::string s;
    for (const auto& one : all) s += one.address + " ";
    return s;
}

// A pad's row in a devices notice or reply ("<n:i> [name:s enabled:i]*"):
// 1 or 0 as it is heard or muted, -1 when the pad is not in it.
inline int rowOf(const osc_test::ParsedReply& devices, const std::string& handle) {
    const int n = devices.argInt(0);
    for (int k = 0; k < n; ++k)
        if (devices.argString(1 + 2 * k) == handle) return devices.argInt(2 + 2 * k);
    return -1;
}

// The last devices notice in `all`; null when there is none.
inline const osc_test::ParsedReply* devicesIn(const Heard& all) {
    const osc_test::ParsedReply* last = nullptr;
    for (const auto& one : all)
        if (one.address == "/clockwork/gamepad/devices") last = &one;
    return last;
}

// The button events from the pad `handle` in `all`, in order.
inline std::vector<const osc_test::ParsedReply*> buttonsOf(const Heard& all, const std::string& handle) {
    std::vector<const osc_test::ParsedReply*> found;
    for (const auto& one : all)
        if (one.address == "/clockwork/gamepad/in/button" && one.argString(0) == handle) found.push_back(&one);
    return found;
}
inline std::vector<const osc_test::ParsedReply*> axesOf(const Heard& all, const std::string& handle) {
    std::vector<const osc_test::ParsedReply*> found;
    for (const auto& one : all)
        if (one.address == "/clockwork/gamepad/in/axis" && one.argString(0) == handle) found.push_back(&one);
    return found;
}

// The client asks to be told of game controllers, and has its acknowledgement.
inline void subscribe(Client& client) {
    client.send(osc_test::message("/clockwork/gamepad/notify/subscribe", 1));
    const Heard all = client.heardUntil([](const Heard& h) {
        for (const auto& one : h)
            if (one.address == "/clockwork/gamepad/notify/subscribe.reply") return true;
        return false;
    });
    INFO("subscribing, heard: " << addresses(all));
    bool acknowledged = false;
    for (const auto& one : all) acknowledged = acknowledged || one.address == "/clockwork/gamepad/notify/subscribe.reply";
    REQUIRE(acknowledged);
}

// The pad's row has become `enabled` in a devices notice.
inline Heard untilRow(Client& client, const std::string& handle, int enabled) {
    return client.heardUntil([&](const Heard& h) {
        const auto* devices = devicesIn(h);
        return devices && rowOf(*devices, handle) == enabled;
    });
}

// `count` button events from the pad have been heard.
inline Heard untilButtons(Client& client, const std::string& handle, size_t count) {
    return client.heardUntil([&](const Heard& h) { return buttonsOf(h, handle).size() >= count; });
}

// A client that asked is told a pad arriving, each thing it does with the
// moment it did it, and its leaving: with what it still held let go first.
inline void aPadIsToldAsItArrivesPlaysAndLeaves(Client& client, const char* name) {
    subscribe(client);
    {
        Pad pad(name);
        Heard all = untilRow(client, pad.handle, 1);
        INFO("the pad arrived, heard: " << addresses(all));
        const auto* devices = devicesIn(all);
        REQUIRE(devices != nullptr);
        CHECK(rowOf(*devices, pad.handle) == 1);

        // a press, with the moment it was pressed
        pad.button(kSouth, true, kMoment + 1);
        all = untilButtons(client, pad.handle, 1);
        auto buttons = buttonsOf(all, pad.handle);
        REQUIRE(buttons.size() == 1);
        CHECK(buttons[0]->argString(1) == "south");
        CHECK(buttons[0]->argInt(2) == 1);        // pressed
        CHECK(buttons[0]->argFloat(3) == 1.0f);
        CHECK(buttons[0]->argInt(4) == 1);        // the edge: it went down
        CHECK(static_cast<uint64_t>(buttons[0]->argInt64(5)) == kMoment + 1);

        // held: the same reading again is no event; its release is one
        pad.button(kSouth, true, kMoment + 2);
        pad.button(kSouth, false, kMoment + 3);
        all = untilButtons(client, pad.handle, 1);
        buttons = buttonsOf(all, pad.handle);
        REQUIRE(buttons.size() == 1);
        CHECK(buttons[0]->argInt(2) == 0);
        CHECK(buttons[0]->argInt(4) == -1);       // it came up
        CHECK(static_cast<uint64_t>(buttons[0]->argInt64(5)) == kMoment + 3);

        // a stick pushed all the way
        pad.axis(kLeftX, 1.0f, kMoment + 4);
        all = client.heardUntil([&](const Heard& h) { return !axesOf(h, pad.handle).empty(); });
        const auto axes = axesOf(all, pad.handle);
        REQUIRE(axes.size() == 1);
        CHECK(axes[0]->argString(1) == "left_x");
        CHECK(axes[0]->argFloat(2) == 1.0f);
        CHECK(static_cast<uint64_t>(axes[0]->argInt64(3)) == kMoment + 4);

        // it leaves with a button down and the stick over: both are let go,
        // and then the devices say it has gone
        pad.button(kEast, true, kMoment + 5);
        untilButtons(client, pad.handle, 1);
        pad.leave(kMoment + 6);
        all = untilRow(client, pad.handle, -1);
        INFO("the pad left, heard: " << addresses(all));
        buttons = buttonsOf(all, pad.handle);
        REQUIRE(buttons.size() == 1);
        CHECK(buttons[0]->argString(1) == "east");
        CHECK(buttons[0]->argInt(2) == 0);
        CHECK(buttons[0]->argInt(4) == -1);
        const auto centred = axesOf(all, pad.handle);
        REQUIRE(centred.size() == 1);
        CHECK(centred[0]->argFloat(2) == 0.0f);
        // the order it was said in: the letting go, then the leaving
        size_t release = all.size(), gone = all.size();
        for (size_t k = 0; k < all.size(); ++k) {
            if (all[k].address == "/clockwork/gamepad/in/button" && all[k].argString(0) == pad.handle) release = k;
            if (all[k].address == "/clockwork/gamepad/devices" && rowOf(all[k], pad.handle) == -1) gone = k;
        }
        CHECK(release < gone);
    }
}

// A pad a client muted is followed but not heard by it, the mute shows in its
// devices, and unmuting it replays nothing: it is heard from the next change.
inline void aMutedPadIsNotHeardUntilItIsUnmuted(Client& client, const char* mutedName, const char* otherName) {
    subscribe(client);
    Pad muted(mutedName);
    Pad other(otherName);
    untilRow(client, other.handle, 1);

    const auto enable = [&](int on) {
        osc_test::Builder b;
        b.begin("/clockwork/gamepad/enable") << muted.handle.c_str() << static_cast<osc::int32>(on);
        client.send(b.end());
    };
    enable(0);
    Heard all = untilRow(client, muted.handle, 0);
    const auto* devices = devicesIn(all);
    REQUIRE(devices != nullptr);
    CHECK(rowOf(*devices, muted.handle) == 0);
    CHECK(rowOf(*devices, other.handle) == 1);

    // The muted pad is pressed, then the other: both are told to the engine
    // in that order, so when the other's is heard the muted one's was not.
    muted.button(kSouth, true, kMoment + 1);
    other.button(kSouth, true, kMoment + 2);
    all = untilButtons(client, other.handle, 1);
    CHECK(buttonsOf(all, other.handle).size() == 1);
    CHECK(buttonsOf(all, muted.handle).empty());

    // Unmuted with the button still down: nothing is replayed, and what it
    // does next is heard.
    enable(1);
    all = untilRow(client, muted.handle, 1);
    CHECK(buttonsOf(all, muted.handle).empty());
    muted.button(kSouth, false, kMoment + 3);
    all = untilButtons(client, muted.handle, 1);
    const auto buttons = buttonsOf(all, muted.handle);
    REQUIRE(buttons.size() == 1);
    CHECK(buttons[0]->argInt(4) == -1);
}

// Sends /clockwork/gamepad/notify/unsubscribe and returns once the engine has
// handled it. The verb has no acknowledgement, so this requests the devices
// list after it and waits for that reply (/clockwork/gamepad/devices.reply):
// the engine handles a client's gamepad verbs in the order sent.
//
// Without this wait a case that sends the unsubscribe and presses a button
// straight away depends on thread timing: a button event is broadcast on the
// thread that presses it, to a client whose subscription is still on. The
// engine and its subscription outlast a test case, so an earlier case can
// have left it on.
inline void unsubscribe(Client& client) {
    client.send(osc_test::message("/clockwork/gamepad/notify/unsubscribe"));
    client.send(osc_test::message("/clockwork/gamepad/devices/list"));
    const auto replied = [](const Heard& h) {
        for (const auto& one : h)
            if (one.address == "/clockwork/gamepad/devices.reply") return true;
        return false;
    };
    const Heard all = client.heardUntil(replied);
    INFO("unsubscribing, heard: " << addresses(all));
    REQUIRE(replied(all));
}

// Returns once the audio thread has handled everything written to the engine
// before this call. It sends /dummy/ping, which the guest answers on the audio
// thread, and waits for /dummy/pong. The audio thread reads its input in the
// order written, so a pad event written earlier has been routed by then.
inline void untilAudioThreadHasReadInput(Client& client) {
    client.send(osc_test::message("/dummy/ping"));
    const auto ponged = [](const Heard& h) {
        for (const auto& one : h)
            if (one.address == "/dummy/pong") return true;
        return false;
    };
    const Heard all = client.heardUntil(ponged);
    INFO("waiting for /dummy/pong, heard: " << addresses(all));
    REQUIRE(ponged(all));
}

// A client that is not subscribed gets no event from a pad. Once it has
// subscribed it gets the pad's next event, and not the one before.
//
// The pad's event is routed on the audio thread, and a full engine handles the
// subscribe on its control thread. Nothing orders the two, so the case waits
// until the audio thread has routed the first press before it subscribes.
// Without the wait, a control thread that handles the subscribe before the
// next audio block makes the engine broadcast the first press to the client.
inline void aClientThatHasNotAskedIsToldNothing(Client& client, const char* name) {
    unsubscribe(client);
    Pad pad(name);
    pad.button(kSouth, true, kMoment + 1);
    untilAudioThreadHasReadInput(client);
    subscribe(client);
    pad.button(kWest, true, kMoment + 2);
    const Heard all = untilButtons(client, pad.handle, 1);
    const auto buttons = buttonsOf(all, pad.handle);
    REQUIRE(buttons.size() == 1);
    CHECK(buttons[0]->argString(1) == "west");
}

} // namespace gamepad_cases
