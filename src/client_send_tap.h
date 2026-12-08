// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * client_send_tap.h — what the clients of the engines in this process send
 * them, told to one listener.
 *
 * Every message a client sends its engine goes in by clockwork_client_send
 * or clockwork_client_send_commit, on a thread of the client's, before the
 * time it is for. The MIDI outlets (embed/MidiOutlet.h) take their copies of
 * the MIDI sends there, so that a host that embeds an engine hands them
 * nothing itself.
 *
 * `base` is the engine's arena (clockwork_lanes_base), which names the
 * engine and is never read. The listener is called once the engine has taken
 * the message, on the sender's thread, and is never the audio thread's. With
 * no listener a send costs one load.
 */
#pragma once

#include <atomic>
#include <cstdint>

namespace clockwork {

using ClientSendTap = void (*)(const void* base, const uint8_t* osc, uint32_t bytes);

inline std::atomic<ClientSendTap>& clientSendTap() {
    static std::atomic<ClientSendTap> tap { nullptr };
    return tap;
}

inline void clientSent(const void* base, const uint8_t* osc, uint32_t bytes) {
    if (const ClientSendTap tap = clientSendTap().load(std::memory_order_acquire)) tap(base, osc, bytes);
}

} // namespace clockwork
