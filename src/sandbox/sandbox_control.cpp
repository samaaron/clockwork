// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//
// The control side for a sandboxed core (lanes_internal.h).
//
// A host's control side handles some requests on the control thread instead
// of the audio thread. The embed layer uses it for gamepad requests
// (embed/EmbedControl.cpp). EmbedControl.cpp, native/GamepadControl.cpp,
// native/OscEgress.cpp and workers/RingReader.cpp are compiled unchanged in a
// sandboxed build. This file implements the lanes functions they call:
//
//   clockwork_control_side()        stores the side and turns on
//                                   clockwork_host_forward() in the module.
//                                   The module then returns the requests it
//                                   cannot answer, and clockwork_tick()
//                                   passes them to side->offer()
//                                   (sandbox_core.cpp).
//   clockwork_control_ring_write()  offer() calls it to put an accepted
//                                   request on core->control, a ring in host
//                                   memory with the layout of a native
//                                   core's control ring. drainControlRing()
//                                   reads it on the control thread.
//   clockwork_egress_nrt_write()    queues a reply on core->outside, which
//                                   clockwork_client_poll() reads.
//   clockwork_ingress_write()       queues an event (a button press, a
//                                   device list) on core->in.
//                                   clockwork_tick() delivers it to the
//                                   module like any client message.
//
// Nothing in this file reads or writes module memory.
#include "sandbox_core.h"

#include "ControlRing.h"
#include "IngressCallCtx.h"
#include "RingBufferWriter.h"
#include "clockwork_module.h"

#include <utility>

using clockwork::sandbox::enter;

extern "C" {

// Call only while the audio thread is not rendering (attach and close): it enters the module to switch
// clockwork_host_forward() on or off. With forwarding off, the module rejects unknown requests itself.
void clockwork_control_side(ClockworkCore* c, const ClockworkControlSide* side) {
    if (!c) return;
    c->side.store(side, std::memory_order_release);
    if (!c->core) return;
    auto set_forward = [&]() { w2c_clockwork_clockwork_host_forward(c->inside, c->core, side ? 1u : 0u); };
    enter(c, set_forward);
}

void clockwork_control_waker(ClockworkCore* c, const ClockworkControlWaker* waker) {
    if (c) c->waker.store(waker, std::memory_order_release);
}

bool clockwork_control_ring_write(ClockworkCore* c, const uint8_t* osc, uint32_t len, uint32_t token) {
    if (!c || !c->control || !osc || len == 0) return false;
    ClockworkCore::ControlRing& ring = *c->control;
    return RingBufferWriter::write(ring.bytes, sizeof ring.bytes, &ring.cursors.head, &ring.cursors.tail,
                                   &ring.cursors.sequence, &ring.cursors.write_lock, osc, len, token);
}

void clockwork_control_count_dropped(ClockworkCore* c, uint32_t n) {
    if (c) c->dropped.fetch_add(n, std::memory_order_relaxed);
}

// ── Replies from the control thread ──

int clockwork_egress_nrt_room(ClockworkCore* c, uint32_t bytes) { return c && c->outside.fits(bytes) ? 1 : 0; }

bool clockwork_egress_nrt_write(ClockworkCore* c, uint32_t token, const uint8_t* osc, uint32_t len) {
    if (!c || !osc || len == 0 || !c->outside.put(osc, len, token, c->blockNtp.load(std::memory_order_relaxed))) return false;
    clockwork::bump(c->said);
    return true;
}

uint32_t clockwork_egress_nrt_max_frame(const ClockworkCore* c) { return c ? c->outside.max() : 0; }

void clockwork_egress_count_undelivered(ClockworkCore*, uint32_t) {}

// The module's core records a subscription itself when the client's subscribe request passes through it, before
// it forwards the request. The copy kept here is only for clockwork_client_wanted().
bool clockwork_client_wants(ClockworkCore* c, uint32_t kinds, bool on) {
    if (!c) return false;
    if (on) c->wanted.fetch_or(kinds, std::memory_order_acq_rel);
    else c->wanted.fetch_and(~kinds, std::memory_order_acq_rel);
    return true;
}
uint32_t clockwork_client_wanted(ClockworkCore* c) { return c ? c->wanted.load(std::memory_order_acquire) : 0; }
void clockwork_client_gone(ClockworkCore* c) {
    if (c) c->wanted.store(0, std::memory_order_release);
}

// ── Events from a subsystem's thread (the gamepad poller) ──

bool clockwork_ingress_write(ClockworkCore* c, const uint8_t* osc, uint32_t len, uint32_t token) {
    return c && osc && len != 0 && clockwork_core_live(c) && c->in.put(osc, len, token);
}

bool clockwork_ingress_write_with(ClockworkCore* c, uint32_t max_bytes, uint32_t token, ClockworkFill fill, void* fill_ctx) {
    uint8_t event[4096];
    if (!c || !fill || max_bytes == 0 || max_bytes > sizeof event) return false;
    const uint32_t n = fill(fill_ctx, event, max_bytes);
    return n != 0 && n <= max_bytes && clockwork_ingress_write(c, event, n, token);
}

}  // extern "C"

namespace clockwork {

// Adds core->control to `reader`, which runs on the control thread. A request stays in the ring until
// core->outside has room for its reply, as with a native core's control ring.
void drainControlRing(RingReader& reader, ClockworkCore* core,
                      std::function<void(const DrainCallCtx&, const uint8_t*, uint32_t)> each,
                      std::function<bool(uint32_t)> alsoWaits) {
    if (!core || !core->control) return;
    ClockworkCore::ControlRing& ring = *core->control;
    const uint32_t room = answerRoom(core->outside.capacity());
    reader.addDrain(
        ring.bytes, sizeof ring.bytes, &ring.cursors.head, &ring.cursors.tail,
        RingReader::OnMessageVerdict(
            [core, room, each = std::move(each), alsoWaits = std::move(alsoWaits)]
            (uint32_t token, const uint8_t* d, uint32_t n, uint32_t) {
                if (!addressEnds(d, n)) return ClockworkDrainVerdict::Consume;   // dropped unanswered
                if (!clockwork_egress_nrt_room(core, room)) return ClockworkDrainVerdict::Retain;
                if (alsoWaits && alsoWaits(room)) return ClockworkDrainVerdict::Retain;
                const DrainCallCtx cc { token, {}, {} };
                each(cc, d, n);
                return ClockworkDrainVerdict::Consume;
            }),
        {});
}

}  // namespace clockwork
