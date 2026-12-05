// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron

/*
 * lanes_internal.h — engine-internal lanes plumbing (not host API).
 *
 * clockwork_egress_nrt_write: the NRT egress *producer*. Engine control-thread
 * subsystems (the OscEgress framer; embedded MIDI/Link tasks) frame
 * [route][osc] into the NRT-out ring through here. It is NOT part of the host
 * ABI — hosts only ever drain egress (clockwork_egress_nrt_drain). It lives here, not
 * in lanes.h, so the public boundary stays strictly write-ingress /
 * read-egress / tick.
 *
 * clockwork_lanes_reset_in_ring / _rt_out_ring / _nrt_out_ring: a fresh epoch
 * for one ring — its head, tail and sequence zeroed — serialising against its
 * producers via their writer spinlocks, since IN and NRT-out producers keep
 * running through a rebuild and a bare store would race an in-flight write.
 * The in ring's at every build; the reply rings' at a new arena only
 * (docs/RESTARTS.md). An egress ring's drain state (sequence-gap tracking)
 * restarts with it — otherwise a second engine boot in the same process
 * counts a spurious sequence gap.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../clockwork_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* token is the token the frame is written with (0 for one nobody asked for).
   False when the ring is full, or when len is more than a frame can carry
   (clockwork_egress_nrt_max_frame): the ring is a fixed size, and a frame
   has to be able to drain. Either refusal is counted
   (PerformanceMetrics::egress_frames_refused). */
bool clockwork_egress_nrt_write(ClockworkCore* core, uint32_t token,
                         const uint8_t* osc, uint32_t len);

/* The most OSC bytes one NRT egress frame of `core` carries: its ring's. */
uint32_t clockwork_egress_nrt_max_frame(const ClockworkCore* core);

/* Whether the NRT egress ring has `bytes` free (0 before init): what the
   control pass checks before it answers a verb, holding the verb back rather
   than have its answers refused. When it has not, the ring's next reader to
   make room wakes the pass (clockwork_egress_nrt_room_made). */
int clockwork_egress_nrt_room(ClockworkCore* core, uint32_t bytes);

/* Bytes in the NRT egress ring that no reader has taken yet (0 before init):
   frames on their way to a client, which the next egress drain hands to the
   transport. */
uint32_t clockwork_egress_nrt_pending(ClockworkCore* core);

/* Ask to be woken by the next reader to make room, for a producer that holds
   a frame after a refused write: it writes once more after asking, for room
   made in between. */
void clockwork_egress_nrt_want_room(ClockworkCore* core);

/* Every reader of the NRT egress ring, after it gives room back
   (clockwork_ring_give_back): wakes the control pass if it holds work for
   room in the ring (clockwork_control_wake). */
void clockwork_egress_nrt_room_made(ClockworkCore* core);

/* One verb onto the control ring (lanes.h), whether or not the engine serves
   it: for the audio thread of an engine whose control pass drains the ring
   and takes what the audio thread hands it (embed/EmbedControl.h). The
   writer every ring has (RingBufferWriter): a ring with no room refuses, and
   nothing here blocks or allocates. It wakes nobody: the audio thread wakes
   its pass once, at the end of its render. False when the ring has no room,
   or before the engine's memory is laid out. */
bool clockwork_control_ring_write(ClockworkCore* core, const uint8_t* osc, uint32_t len, uint32_t token);
/* Adds `n` to PerformanceMetrics::messages_dropped: requests a control side
   could not write to its control ring because the ring was full. Audio
   thread. */
void clockwork_control_count_dropped(ClockworkCore* core, uint32_t n);

/* Returns why a sandboxed core's module trapped (src/sandbox), or NULL if it
   has not trapped. Always NULL for a native core. Any thread. */
const char* clockwork_core_fault(ClockworkCore* core);
/* For tests: makes a sandboxed core's module trap during its next
   clockwork_tick(), as a memory bug in the core or the guest could. Does
   nothing for a native core. Any thread. */
void clockwork_core_test_trap(ClockworkCore* core);

/* The control side of a host that ticks the engine itself and answers some
   verbs off the audio thread (an attached engine that asked for a subsystem
   which needs one: embed/EmbedControl.h). A /clockwork/ verb the audio thread
   does not answer is OFFERED to it, on the audio thread, before it is
   refused or forwarded to a host's front (clockwork_host_forward_route):
   true when the verb is the control side's, which has then put it on the
   control ring for its pass, or counted it dropped; false for a verb that is not, which
   goes on as it would have. The liveness verbs are never offered: the audio
   thread answers them whoever is listening. `offer` never blocks, allocates
   or locks.

   One pointer, so the audio thread always calls a function with its own
   context. Set before the first tick and cleared (NULL) after the last; the
   struct outlives both. */
typedef struct ClockworkControlSide {
    bool (*offer)(void* ctx, const void* call_ctx, const uint8_t* osc, size_t len);
    void* ctx;
} ClockworkControlSide;
void clockwork_control_side(ClockworkCore* core, const ClockworkControlSide* side);

/* Block until the engine has said something since `*seen` — a block that
   wrote the RT egress ring, an NRT egress write, or clockwork_egress_wake —
   or `timeout_ms` passes (UINT32_MAX: no deadline), or the core begins to
   close. `*seen` becomes the count now. 1 when it moved, 0 when the time
   passed first, -1 when the core closed under the wait (and at once for a
   core closing or gone). The wait holds the core (clockwork_core.h). Any
   thread but the audio thread; what clockwork_client_wait is in the engine's
   process. */
int clockwork_egress_wait(ClockworkCore* core, uint32_t* seen, uint32_t timeout_ms);

/* Move the count and wake every waiter, as if the engine had said something:
   for a host ending a wait it parked (clockwork_client_wake). Any thread. */
void clockwork_egress_wake(ClockworkCore* core);

/* Sets whether a thread other than the audio thread is draining the NRT
   egress ring. While `drained` is true, messages written off the
   audio thread go to that ring under its lock. Otherwise they go to the
   audio thread's ring. Call when that reader starts and stops, while the
   audio thread is not rendering. */
void clockwork_egress_nrt_drained(ClockworkCore* core, bool drained);

/* Count `n` deliveries the transport could not make for a frame that left an
   egress ring (PerformanceMetrics::egress_frames_undelivered): whoever hands
   egress to a transport, after each frame. */
void clockwork_egress_count_undelivered(ClockworkCore* core, uint32_t n);

void clockwork_lanes_reset_in_ring(ClockworkCore* core);
void clockwork_lanes_reset_rt_out_ring(ClockworkCore* core);
void clockwork_lanes_reset_nrt_out_ring(ClockworkCore* core);

#ifdef __cplusplus
}

#include "../in_ring_door.h"

struct RingPart;   // workers/RingBufferWriter.h

// clockwork_egress_nrt_write with the OSC laid down from `parts` end to end,
// nothing gathered first: for a frame made of pieces held apart. The same
// refusals, counted the same.
bool clockwork_egress_nrt_write_parts(ClockworkCore* core, uint32_t token,
                                      const RingPart* parts, uint32_t n_parts);

// clockwork_ingress_write, saying which of its two refusals it made: full (a
// moment: try again) or no instance (answered: the refusal is on the NRT
// egress for the source, and the message is done with). For a door of the
// engine's own that holds a message while the ring is full and must not hold
// one that has been answered — a shm peer's plane.
InRingWrite clockwork_ingress_write_status(ClockworkCore* core, const uint8_t* osc, uint32_t len, uint32_t token);

// clockwork_ingress_write_with, saying which refusal it made, for a caller
// that tells a full ring (a moment) from a message too big for it (for good).
InRingWrite clockwork_ingress_write_with_status(ClockworkCore* core, uint32_t max_bytes, uint32_t token,
                                                ClockworkFill fill, void* ctx);
#endif
