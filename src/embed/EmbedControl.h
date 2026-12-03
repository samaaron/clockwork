// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * EmbedControl.h — the control side of an engine its host ticks.
 *
 * An attached engine (clockwork_embed_attach) answers what it is asked on the
 * audio thread, inside the render. A subsystem whose verbs cannot be answered
 * there — game controllers: their handler locks and allocates — needs a pass
 * off the audio thread, as a booted engine has (ClockworkEngine). This is
 * that pass for an attached engine, made of the booted engine's pieces and
 * nothing of its own:
 *
 *   RingReader          the pass: on a thread of its own, or the host's
 *   the control ring    the engine's own (lanes.h), drained as a booted
 *                       engine drains it (ControlRing.h)
 *   OscEgress           the answers, into the core's NRT-out ring
 *   GamepadControl      the handler for "gamepad/"
 *
 * What differs is who writes the ring. A booted engine SERVES it, and its
 * client writes every control verb there. This one does not: its client's
 * verbs all ride the in ring, in order with one another, and the audio
 * thread puts on the control ring the ones that are this side's. It is
 * offered each verb it does not answer itself (lanes_internal.h,
 * clockwork_control_side); this side takes the namespaces it has a handler
 * for and leaves the rest, which are refused where they always were.
 * Everything else an attached engine answers — the clock, the switches for
 * what a client is told, a host's MIDI — stays on the audio thread, in order
 * with the audio (test_embed.cpp, test_embed_midi.cpp).
 *
 * Built where a subsystem that needs it is (CLOCKWORK_GAMEPAD).
 */
#pragma once

#include "GamepadControl.h"
#include "OscEgress.h"
#include "RingReader.h"
#include "clockwork_core.h"
#include "lanes/lanes.h"            // ClockworkControlWaker
#include "lanes/lanes_internal.h"   // ClockworkControlSide
#include "log_limit.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

class EmbedControl {
public:
    // The control side `flags` (CLOCKWORK_EMBED_*, clockwork_embed.h) ask for
    // on `core`, up and taking verbs; null when they ask for none. Before the
    // host's first render.
    static std::unique_ptr<EmbedControl> make(ClockworkCore* core, uint32_t flags);
    // After the host's last render, and before the core's client and the core
    // close: the audio thread is told there is no control side, the pass
    // stops, then the subsystems it called into.
    ~EmbedControl();
    EmbedControl(const EmbedControl&) = delete;
    EmbedControl& operator=(const EmbedControl&) = delete;

    // ONE pass on the calling thread, for a host that runs the pass
    // (CLOCKWORK_EMBED_HOST_CONTROL). False, and nothing done, when the
    // engine's own thread runs it.
    bool pass();
    // AUDIO THREAD, at the end of a render: a pass, if the render handed
    // anything over. Never blocks.
    void rendered() noexcept;
    // Hold the pass still while the core is built again
    // (clockwork_embed_reconfigure), and let it go.
    void pause();
    void resume();

private:
    EmbedControl(ClockworkCore* core, bool hostRuns);
    // AUDIO THREAD: ClockworkControlSide::offer.
    static bool offer(void* ctx, const void* callCtx, const uint8_t* data, std::size_t len);

    ClockworkCore* const mCore;
    const bool           mHostRuns;
    OscEgress            mEgress;
    GamepadControl       mGamepad;
    RingReader           mReader{ "clockwork-control" };
    // The render handed something over: a pass is wanted at its end.
    std::atomic<bool>    mHanded{ false };
    // A verb the control ring had no room for: said eight times, counted
    // every time (PerformanceMetrics::messages_dropped).
    clockwork::LogLimit  mDroppedLog = clockwork::LogLimit::first(8);
    const ClockworkControlSide  mSide{ &EmbedControl::offer, this };
    // What wakes the pass while it has a thread of its own (lanes.h): a
    // reader of the NRT egress ring that made room for a verb's answers.
    const ClockworkControlWaker mWaker{ [](void* reader) { static_cast<RingReader*>(reader)->wake(); }, &mReader };
};
