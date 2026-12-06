// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron
/*
 * OscEgress.cpp — deferred egress: frame on the producer side, dispatch to the
 * injected IOscTransport on the gateway side. No address/socket knowledge here.
 */
#include "clockwork_prefix.h"
#include "clockwork_sys.h"
#include "clockwork_config.h"   // clockwork_log
#include "OscEgress.h"

#include "IOscTransport.h"
#include "comms/EgressRouter.h"
#include "osc_debug.h"
#include "lanes/lanes.h"           // clockwork_lanes_base: the arena, for the generation
#include "lanes/lanes_internal.h"  // clockwork_egress_nrt_write (NRT egress producer), the undelivered count
#include "shared_memory.h"         // arenaInstanceGeneration
#include "OscBuilder.h"
#include "osc/OscOutboundPacketStream.h"
#include <array>
#include <cstring>

void OscEgress::init(IOscTransport*                                  transport,
                     const std::function<void(const std::string&)>*  onDebug) {
    mTransport = transport;
    mOnDebug   = onDebug;
}

// ── Producer side: frame the OSC into the NRT-out ring ────────────────────────

void OscEgress::frame(uint32_t token, const uint8_t* osc, uint32_t size) {
    // The lanes NRT egress producer (src/lanes/lanes.cpp) owns the NRT-out
    // ring location and the producer lock.
    if (clockwork_egress_nrt_write(mCore, token, osc, size)) return;

    // Never silently. A frame the ring refuses is logged, and one too big for
    // a frame ever to carry is answered with an error in its place, so the
    // caller is not left waiting for a reply that cannot come. (A ring that is
    // full is back-pressure, and the message was not lost for its size: the
    // next pass has room.) The address is the packet's first string.
    const char* address = reinterpret_cast<const char*>(osc);
    const size_t addressLen = strnlen(address, size);
    const uint32_t most = clockwork_egress_nrt_max_frame(core());
    if (size <= most) {
        clockwork_log(mCore, "[egress] ring full: %.*s (%u bytes) dropped",
                      static_cast<int>(addressLen), address, size);
        return;
    }
    clockwork_log(mCore, "[egress] %.*s is %u bytes, more than the %u a frame carries — "
                  "answered with an error instead",
                  static_cast<int>(addressLen), address, size, most);
    if (addressLen == size) return;   // no address to answer to
    clockwork_sys_refuse(osc, size, "the reply is too big for the engine's egress",
        generationNow(),
        [&](const uint8_t* d, uint32_t n) {
            clockwork_egress_nrt_write(mCore, token, d, n);
        });
}

// The guest instance's generation now, off the arena (docs/RESTARTS.md): what
// every refusal, statechange and setup from here carries. The engine keeps no
// count of its own; a reader of the arena in another process reads the same.
uint32_t OscEgress::generationNow() const {
    void* base = clockwork_lanes_base(mCore);
    return base ? arenaInstanceGeneration(base) : 0u;
}

void OscEgress::reply(uint32_t token, const uint8_t* data, uint32_t size) {
    frame(token, data, size);
}

void OscEgress::refuse(uint32_t token, const uint8_t* data, uint32_t size, const char* reason) {
    clockwork_sys_refuse(data, size, reason, generationNow(),
        [this, token](const uint8_t* d, uint32_t n) { reply(token, d, n); });
}

void OscEgress::broadcastToTargets(const uint8_t* data, uint32_t size) {
    if (wanted(CLOCKWORK_WANTS_NOTIFY)) frame(0, data, size);
}

void OscEgress::broadcastClockNotify(const uint8_t* data, uint32_t size) {
    if (wanted(CLOCKWORK_WANTS_CLOCK)) frame(0, data, size);
}

void OscEgress::broadcastMidiNotify(const uint8_t* data, uint32_t size) {
    if (wanted(CLOCKWORK_WANTS_MIDI)) frame(0, data, size);
}

void OscEgress::broadcastGamepadNotify(const uint8_t* data, uint32_t size) {
    if (wanted(CLOCKWORK_WANTS_GAMEPAD)) frame(0, data, size);
}

void OscEgress::broadcastOscNotify(const uint8_t* data, uint32_t size) {
    if (wanted(CLOCKWORK_WANTS_OSC)) frame(0, data, size);
}

void OscEgress::debug(const char* text, uint32_t len) {
    std::array<char, 1024> pkt{};
    uint32_t p = clockwork::buildDebugOsc(pkt.data(), text, len);
    frame(0, reinterpret_cast<const uint8_t*>(pkt.data()), p);
}

// ── Gateway side: dispatch one framed message to the transport / onDebug ─────

void OscEgress::dispatchEgress(uint32_t token, uint64_t ntp, const uint8_t* osc, uint32_t oscLen) {
    // Engine pre-dispatch hook. It may consume the message by answering
    // true; the engine's current hook inspects nothing and never does.
    if (mInterceptor && mInterceptor(osc, oscLen)) return;
    if (!mTransport) return;
    // The one rule, shared with a host that drains egress itself, and what
    // the transport could not deliver counted, as such a host counts it.
    const std::function<void(const std::string&)> onDebug =
        [this](const std::string& s) { deliverDebug(s.data(), static_cast<uint32_t>(s.size())); };
    clockwork_egress_count_undelivered(
        mCore, clockwork_route_egress(*mTransport, token, ntp, osc, oscLen, onDebug));
}


void OscEgress::deliverDebug(const char* text, uint32_t len) {
    if (mOnDebug && *mOnDebug) (*mOnDebug)(std::string(text, len));
}

// ── What the client asked to be told: the core's switches (lanes.h) ──────────

bool OscEgress::want(uint32_t kinds, bool on) {
    return clockwork_client_wants(mCore, kinds, on);
}

bool OscEgress::wanted(uint32_t kind) const {
    return (clockwork_client_wanted(mCore) & kind) != 0u;
}

// ── Small generic lifecycle broadcasts ───────────────────────────────────────

// The reason is a guest's words, at any length it gave them (a boot error,
// up to the 511 bytes the boot keeps): the packet takes them whole.
// ... and the guest instance's generation (docs/RESTARTS.md): on restarting
// the one closing, on running after a rebuild the one opened, otherwise the
// one the instance has.
static OscPacket stateChange(const char* state, const char* reason, uint32_t generation) {
    return oscPacketOf(128 + std::strlen(state) + std::strlen(reason),
                       [&](osc::OutboundPacketStream& s) {
        s << osc::BeginMessage(CLOCKWORK_SYS("statechange"))
          << state
          << reason
          << static_cast<osc::int32>(generation)
          << osc::EndMessage;
    });
}

void OscEgress::sendStateChange(const char* state, const char* reason) {
    if (!wanted(CLOCKWORK_WANTS_NOTIFY)) return;
    const OscPacket packet = stateChange(state, reason, generationNow());
    broadcastToTargets(packet.ptr(), packet.size());
}

// Caller-targeted statechange. Connection-oriented clients (TCP/UDS/pipe)
// can only register AFTER engine init, so the boot-time statechange
// broadcast never reaches them; a new registrant is sent the current
// lifecycle state directly (see the /clockwork/notify handler).
// Deliberately state-only: /clockwork/setup is a rebuild EVENT and must
// never be replayed to late joiners.
void OscEgress::sendStateChangeTo(uint32_t token, const char* state, const char* reason) {
    const OscPacket packet = stateChange(state, reason, generationNow());
    // reply routing: this is part of the direct response to the caller's
    // /clockwork/notify, and must also reach in-process (embedder) callers.
    reply(token, packet.ptr(), packet.size());
}

static OscPacket audioSource(const char* source) {
    return oscPacketOf(64 + std::strlen(source), [&](osc::OutboundPacketStream& s) {
        s << osc::BeginMessage(CLOCKWORK_SYS("audio/source")) << source << osc::EndMessage;
    });
}

void OscEgress::sendAudioSource(const char* source) {
    if (!wanted(CLOCKWORK_WANTS_NOTIFY)) return;
    const OscPacket packet = audioSource(source);
    broadcastToTargets(packet.ptr(), packet.size());
}

// Sent to one client as part of the reply to its /clockwork/notify, after
// the statechange.
void OscEgress::sendAudioSourceTo(uint32_t token, const char* source) {
    const OscPacket packet = audioSource(source);
    reply(token, packet.ptr(), packet.size());
}
