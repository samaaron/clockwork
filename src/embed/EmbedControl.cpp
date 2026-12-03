// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * EmbedControl.cpp — see EmbedControl.h.
 */
#include "clockwork_prefix.h"
#include "EmbedControl.h"

#include "ControlRing.h"
#include "IngressCallCtx.h"
#include "clockwork_config.h"   // clockwork_log
#include "clockwork_embed.h"    // CLOCKWORK_EMBED_*
#include "clockwork_sys.h"      // CLOCKWORK_REFUSED_UNKNOWN
#include "core_state.h"         // metrics_in
#include "shared_memory.h"      // PerformanceMetrics

#include <cstring>

std::unique_ptr<EmbedControl> EmbedControl::make(ClockworkCore* core, uint32_t flags) {
    if (!core || (flags & CLOCKWORK_EMBED_GAMEPAD) == 0u) return nullptr;
    return std::unique_ptr<EmbedControl>(new EmbedControl(core, (flags & CLOCKWORK_EMBED_HOST_CONTROL) != 0u));
}

EmbedControl::EmbedControl(ClockworkCore* core, bool hostRuns) : mCore(core), mHostRuns(hostRuns) {
    mEgress.setCore(core);
    mGamepad.init(&mEgress);
    // The audio thread puts only this side's verbs on the ring (offer), so
    // what is drained is a controller's; anything else is refused as no verb.
    clockwork::drainControlRing(mReader, core, [this](const DrainCallCtx& cc, const uint8_t* d, uint32_t n) {
        if (!mGamepad.handleGamepadCommand(cc, d, n)) mEgress.refuse(cc.token, d, n, CLOCKWORK_REFUSED_UNKNOWN);
    });
    if (!mHostRuns) {
        mReader.start();
        clockwork_control_waker(mCore, &mWaker);
    }
    clockwork_control_side(mCore, &mSide);
}

EmbedControl::~EmbedControl() {
    // The order a booted engine stops in (ClockworkEngine::stop): no more
    // verbs come over, nothing wakes the pass, the pass stops, and only then
    // the subsystem its handler calls into.
    clockwork_control_side(mCore, nullptr);
    if (!mHostRuns) clockwork_control_waker(mCore, nullptr);
    mReader.stop();
    mGamepad.shutdown();
}

bool EmbedControl::pass() {
    if (!mHostRuns) return false;
    mReader.pass();
    return true;
}

void EmbedControl::rendered() noexcept {
    if (!mHostRuns && mHanded.exchange(false, std::memory_order_relaxed)) mReader.wake();
}

void EmbedControl::pause()  { mReader.pause(); }
void EmbedControl::resume() { mReader.resume(); }

bool EmbedControl::offer(void* ctx, const void* callCtx, const uint8_t* data, std::size_t len) {
    auto* self = static_cast<EmbedControl*>(ctx);
    // The namespaces with a handler here; the rest is not this side's.
    if (len <= CLOCKWORK_SYS_LEN("gamepad/")
        || std::memcmp(data, CLOCKWORK_SYS("gamepad/"), CLOCKWORK_SYS_LEN("gamepad/")) != 0)
        return false;
    // Onto the engine's control ring, with the token it came with. The ring
    // carries no time: a controller's verb is acted on when the pass takes it.
    const auto* cc = static_cast<const DrainCallCtx*>(callCtx);
    if (clockwork_control_ring_write(self->mCore, data, static_cast<uint32_t>(len), cc ? cc->token : 0)) {
        self->mHanded.store(true, std::memory_order_relaxed);
        return true;
    }
    // No room in the ring: dropped, counted, and said the first few times.
    // The sender gets no reply, as on a booted engine whose own hand-over is
    // full (ClockworkEngine::nrtForwardSink).
    if (PerformanceMetrics* metrics = clockwork::metrics_in(clockwork::arena_base(self->mCore)))
        metrics->messages_dropped.fetch_add(1, std::memory_order_relaxed);
    if (self->mDroppedLog.say()) {
        std::size_t a = 0;
        while (a < len && a < 64 && data[a] != '\0') ++a;
        clockwork_log(self->mCore, "WARNING: control message %.*s of %u bytes dropped — the control ring was full",
                      static_cast<int>(a), reinterpret_cast<const char*>(data), static_cast<unsigned>(len));
    }
    return true;
}
