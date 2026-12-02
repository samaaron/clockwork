// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron
/*
 * GamepadControl.cpp — see GamepadControl.h. The Rust subsystem runs its
 * device IO on its own poll thread; its callback may fire off the audio
 * thread, so everything it touches (the egress ring) is already thread-safe.
 */
#include "clockwork_prefix.h"
#include "GamepadControl.h"

#include "IngressCallCtx.h"
#include "OscEgress.h"
#include "SubscribeAck.h"
#include "clockwork_gamepad.h"
#include "clockwork_config.h"   // clockwork_log
#include "EventIngress.h"       // an event enters the in ring where it is to lie
#include "lanes/lanes.h"        // clockwork_ingress_write: a change in what is there enters like any other
#include "osc/OscReceivedElements.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

ClockworkCore* GamepadControl::core() const { return mEgress ? mEgress->core() : nullptr; }

void GamepadControl::init(OscEgress* egress) {
    mEgress = egress;
    if (!mGamepad) {
        mGamepad = clockwork_gamepad_create(this, &GamepadControl::emitCb, &GamepadControl::eventCb);
    }
}

void GamepadControl::shutdown() {
    if (mGamepad) {
        clockwork_gamepad_destroy(mGamepad);
        mGamepad = nullptr;
    }
}

bool GamepadControl::handleGamepadCommand(const DrainCallCtx& meta, const uint8_t* data, uint32_t size) {
    const uint32_t token = meta.token;
    if (size < CLOCKWORK_SYS_LEN("gamepad/") + 1 ||
        std::memcmp(data, CLOCKWORK_SYS("gamepad/"), CLOCKWORK_SYS_LEN("gamepad/")) != 0) return false;
    // Hold the token for synchronous emitCb REPLYs during this call (see header).
    mReplyToken = token;

    // The client's switch for the kind (lanes.h), turned here for a verb that
    // reached the control pass by the control ring a client writes; one the
    // audio thread handed over had it turned there (clockwork_wants_route), and
    // this changes nothing. The address is the leading, NUL-terminated OSC
    // string.
    const char* addr = reinterpret_cast<const char*>(data);
    const bool subscribe = std::strcmp(addr, CLOCKWORK_SYS("gamepad/notify/subscribe")) == 0;
    if (mEgress && (subscribe || std::strcmp(addr, CLOCKWORK_SYS("gamepad/notify/unsubscribe")) == 0))
        mEgress->want(CLOCKWORK_WANTS_GAMEPAD, subscribe);

    // What the verb comes to is the subsystem's to say, the subscribe verbs
    // among them: asking to be told is answered with the devices there are
    // now, every time it is asked, as on the web (rust/clockwork-gamepad,
    // Registry::answer). Anything that is no verb it refuses.
    if (mGamepad)
        if (const char* refusal = clockwork_gamepad_handle_osc(mGamepad, data, size); refusal && mEgress)
            mEgress->refuse(token, data, size, refusal);
    // The acknowledgement after the devices, so a client that waits on it has
    // them when it comes.
    if (subscribe)
        ackSubscribeIfTokened(mEgress, token, data, size, CLOCKWORK_SYS("gamepad/notify/subscribe.reply"));
    return true;
}

// Hotplug logging. /clockwork/gamepad/devices broadcasts fire only on connect/
// disconnect/enable changes and an explicit /clockwork/gamepad/refresh, so this
// is flood-safe. Per-event traffic (/clockwork/gamepad/in/axis, /clockwork/gamepad/in/button) is
// deliberately not logged. Payload: <n:i> [name:s enabled:i]*
static void logGamepadDevicesChange(ClockworkCore* core, const uint8_t* data, uint32_t len) {
    if (std::strcmp(reinterpret_cast<const char*>(data), CLOCKWORK_SYS("gamepad/devices")) != 0) return;
    std::string names;
    try {
        osc::ReceivedMessage msg(osc::ReceivedPacket(
            reinterpret_cast<const char*>(data),
            static_cast<osc::osc_bundle_element_size_t>(len)));
        auto it = msg.ArgumentsBegin();
        if (it == msg.ArgumentsEnd() || !it->IsInt32()) return;
        const int n = it->AsInt32Unchecked(); ++it;
        for (int i = 0; i < n && it != msg.ArgumentsEnd(); ++i) {
            if (!it->IsString()) return;
            if (!names.empty()) names += ", ";
            names += it->AsStringUnchecked(); ++it;   // name
            if (it != msg.ArgumentsEnd()) ++it;       // enabled flag
        }
    } catch (...) { return; }
    clockwork_log(core, "[gamepad] devices: [%s]", names.c_str());
}

// A reply goes to its caller. A devices change goes into the IN ring from its
// bytes, and what a pad did (eventCb) is written there where it lies, to be
// answered on the audio thread by clockwork_event_route — see
// MidiControl::emitCb.
void GamepadControl::emitCb(void* ctx, int32_t kind, const uint8_t* osc, uint32_t len) {
    auto* self = static_cast<GamepadControl*>(ctx);
    if (!self->mEgress) return;
    if (kind == CLOCKWORK_GAMEPAD_EMIT_REPLY) {
        self->mEgress->reply(self->mReplyToken, osc, len);
    } else {
        logGamepadDevicesChange(self->core(), osc, len);
        if (!clockwork_ingress_write(self->mEgress->core(), osc, len, 0)) {
            if (self->mDroppedLog.say())
                clockwork_log(self->core(), "WARNING: gamepad event %s dropped — IN ring full",
                              reinterpret_cast<const char*>(osc));
        }
    }
}

void GamepadControl::eventCb(void* ctx, uint32_t room, ClockworkFill fill, void* fillCtx) {
    auto* self = static_cast<GamepadControl*>(ctx);
    if (!self->mEgress) return;
    clockwork_event_ingress(self->mEgress->core(), room, fill, fillCtx, self->mDroppedLog, "gamepad");
}
