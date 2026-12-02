// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron
/*
 * clockwork_gamepad.h — C ABI for the clockwork gamepad subsystem (Rust: gilrs,
 * or Apple's GameController framework on macOS).
 *
 * The C++ engine boundary (src/native/GamepadControl) creates one instance per
 * core, supplying one thread-safe host callback, and forwards decoded
 * "/clockwork/gamepad/" OSC into it via clockwork_gamepad_handle_osc(). The device
 * IO lives on a process-global poll thread (created on first use, kept for the
 * life of the process — gilrs's hotplug machinery has no shutdown path) and
 * never touches the audio thread; an instance is a core's *registration*
 * against it. What the pads say reaches every core registered, and which of
 * them a core hears is that core's own. Results return through the callback, which
 * may fire on the poll thread. Replies ("/clockwork/gamepad/devices.reply") are
 * emitted synchronously on the caller's thread.
 *
 * Must match rust/clockwork-gamepad/src/ffi.rs.
 */
#ifndef CLOCKWORK_SS_GAMEPAD_H
#define CLOCKWORK_SS_GAMEPAD_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque handle. */
typedef struct ClockworkGamepad ClockworkGamepad;

/* `kind` codes for clockwork_gamepad_emit_fn. Must match clockwork_osc::ffi's
 * EMIT_* values (shared with clockwork_midi.h). */
#define CLOCKWORK_GAMEPAD_EMIT_BROADCAST 0 /* fan out to the /clockwork/gamepad/notify audience */
#define CLOCKWORK_GAMEPAD_EMIT_REPLY 1     /* reply to the current caller */

/* Emit an OSC packet to the engine: BROADCAST for the "/clockwork/gamepad/devices"
 * push, REPLY for "/clockwork/gamepad/devices.reply". `osc`/`len` are only
 * valid for the duration of the call. May fire on the poll thread. */
typedef void (*clockwork_gamepad_emit_fn)(void* ctx, int32_t kind, const uint8_t* osc, uint32_t len);

/* Write one event into `room` bytes at `at`; the bytes written, 0 for none.
 * Called with the in ring's writer lock held: it writes and does nothing
 * else. It may be called more than once for one event, or not at all, and
 * writes the same bytes each time. */
typedef uint32_t (*clockwork_gamepad_fill_fn)(void* fill_ctx, uint8_t* at, uint32_t room);

/* A "/clockwork/gamepad/in/" event for the engine's in ring, written where it
 * is to lie: the engine reserves `room` bytes, has `fill` write the event
 * into them and commits what it wrote (lanes.h,
 * clockwork_ingress_write_with). `fill`/`fill_ctx` are only valid for the
 * duration of the call. Fires on the poll thread. */
typedef void (*clockwork_gamepad_event_fn)(void* ctx, uint32_t room,
                                           clockwork_gamepad_fill_fn fill, void* fill_ctx);

/* Register a core's callbacks (starting the process-global device IO on first
 * use). `ctx` and the callbacks must outlive the instance. NULL on failure. */
ClockworkGamepad* clockwork_gamepad_create(void* ctx, clockwork_gamepad_emit_fn emit,
                                           clockwork_gamepad_event_fn event);

/* Deregister the core; no callback reaches it after this returns. The last
 * core's also stops all rumble, and the poll thread parks until the next
 * clockwork_gamepad_create. */
void clockwork_gamepad_destroy(ClockworkGamepad* handle);

/* Feed one decoded "/clockwork/gamepad/" OSC packet (off the audio thread).
 * A verb that asks what there is (devices/list, notify/subscribe) is answered
 * with "/clockwork/gamepad/devices.reply" through the callback before this
 * returns. Returns NULL when it was a verb and was taken; otherwise why it was refused,
 * a static string to answer the caller with: "unknown clockwork verb" or
 * "malformed". */
const char* clockwork_gamepad_handle_osc(ClockworkGamepad* handle, const uint8_t* data, uint32_t len);

/* ── Scripted pads ────────────────────────────────────────────────────────
 * A pad that is no device: a program says what it does. It goes through
 * everything a device's pad does from the reading on, and reaches every core
 * registered, on the caller's thread and at the moment the caller gives. What
 * a test presses: no hardware, and no clock but the one it is given. Give it
 * a name no device has. */

/* A scripted pad arrives, named `name`. Its id, for the calls below; 0 for a
 * name that cannot be read. */
uint32_t clockwork_gamepad_scripted_arrive(const char* name);
/* It reads button `button` (an index into the canonical names) as `pressed`
 * at `value`, at the OSC time `when`. Only a change is told. */
void clockwork_gamepad_scripted_button(uint32_t id, uint32_t button, int32_t pressed, float value, uint64_t when);
/* It reads axis `axis` at `value`, at the OSC time `when`. */
void clockwork_gamepad_scripted_axis(uint32_t id, uint32_t axis, float value, uint64_t when);
/* It leaves at the OSC time `when`: what it held is let go, then every core
 * is told it has gone. */
void clockwork_gamepad_scripted_leave(uint32_t id, uint64_t when);

#ifdef __cplusplus
}
#endif

#endif /* CLOCKWORK_SS_GAMEPAD_H */
