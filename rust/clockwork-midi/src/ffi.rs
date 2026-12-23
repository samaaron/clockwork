// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron
//! Native C ABI for the MIDI subsystem — the boundary the C++ engine links against.
//!
//! Each core's engine makes a handle, supplying three host callbacks, and feeds it
//! decoded-from-the-wire `/clockwork/midi/*` OSC via [`clockwork_midi_handle_osc`].
//! The handles share the process's MIDI ([`ProcessMidi`]): one midir device IO
//! (and midir's own input thread), which never touches the audio thread.
//! Clock-OUT generation lives engine-side in MidiClockOut.
//!
//! Data flows back to the engine through the callbacks:
//! * `emit` — a `/clockwork/midi/ports*` OSC packet to inject into the RT IN
//!   ring / reply to its asker.
//! * `event` — a `/clockwork/midi/in/*` event, written straight into the room
//!   the engine reserves for it in the RT IN ring: this runs on the system's
//!   MIDI thread, and builds nothing on the way.
//! * `clock` — one 0xF8 pulse → ClockworkClock (pulse-count beat + estimate).
//! * `transport` — Start/Continue/Stop/SongPosition → ClockworkClock transport.
//!
//! Callbacks may fire on the midir input thread, so the engine's implementations
//! must be thread-safe.

use std::collections::HashSet;
use std::ffi::{c_char, c_void};
use std::ptr;
use std::slice;
use std::sync::{Arc, Mutex, Weak};

use crate::device::{InputCallback, MidiIo};
use clockwork_log::ClockworkCore;
use crate::message::MidiMessage;
use crate::schema::{decode_out, encode_ports, encode_ports_reply, in_room, write_in, OutCommand};
use crate::sync::{transport_event, TransportEvent};

// The callbacks' shapes (emit for `/clockwork/midi/ports*` packets, event for
// `/clockwork/midi/in/*`), kind codes and panic fence: shared across the
// subsystem C ABIs — see clockwork_osc::ffi.
pub use clockwork_osc::ffi::{event_with, no_unwind, EmitFn, EventFn, FillFn, EMIT_BROADCAST, EMIT_REPLY};
use clockwork_osc::Refusal;
/// One MIDI clock pulse (0xF8) for an input port → the engine, which anchors the
/// timeline beat on the pulse count and estimates tempo engine-side (not here).
/// `norm` is the normalised handle the engine keys the timeline on; `raw` is the
/// friendly OS device name for display; `ts_us` is the pulse's OS timestamp (µs).
/// Strings are not NUL-terminated; all args valid only during the call.
pub type ClockFn = extern "C" fn(
    ctx: *mut c_void,
    norm: *const u8, norm_len: u32,
    raw: *const u8, raw_len: u32,
    ts_us: u64,
);
/// Transport intent for one input port: kind 0=Start 1=Continue 2=Stop
/// 3=Position; `beat` is the target beat for Start/Position, `-1` otherwise.
/// `norm`/`raw` as in [`ClockFn`].
pub type TransportFn = extern "C" fn(
    ctx: *mut c_void,
    norm: *const u8, norm_len: u32,
    raw: *const u8, raw_len: u32,
    kind: i32, beat: f64,
);

/// Transport `kind` codes shared with the C++ side.
pub const TRANSPORT_START: i32 = 0;
pub const TRANSPORT_CONTINUE: i32 = 1;
pub const TRANSPORT_STOP: i32 = 2;
pub const TRANSPORT_POSITION: i32 = 3;

/// The host callbacks + opaque context, bundled and made Send/Sync so the helper
/// threads can hold a copy. Safety: the C++ engine guarantees `ctx` outlives the
/// instance and the callbacks are thread-safe.
#[derive(Clone, Copy)]
struct Host {
    ctx: *mut c_void,
    emit: EmitFn,
    event: EventFn,
    clock: ClockFn,
    transport: TransportFn,
}
// SAFETY: `ctx` is an opaque token this crate never dereferences, only hands
// back to the callbacks, and the C++ engine's contract is that it outlives
// the instance and the callbacks are thread-safe; fn pointers are Send + Sync.
unsafe impl Send for Host {}
// SAFETY: as above.
unsafe impl Sync for Host {}

impl Host {
    fn emit(&self, kind: i32, osc: &[u8]) {
        (self.emit)(self.ctx, kind, osc.as_ptr(), osc.len() as u32);
    }
    fn clock(&self, norm: &str, raw: &str, ts_us: u64) {
        (self.clock)(
            self.ctx,
            norm.as_ptr(), norm.len() as u32,
            raw.as_ptr(), raw.len() as u32,
            ts_us,
        );
    }
    fn transport(&self, norm: &str, raw: &str, kind: i32, beat: f64) {
        (self.transport)(
            self.ctx,
            norm.as_ptr(), norm.len() as u32,
            raw.as_ptr(), raw.len() as u32,
            kind, beat,
        );
    }
}

/// Shared with the midir input thread. `muted` holds ports the host has
/// explicitly opted out of clock-following via `/clockwork/midi/clock/sync … 0`; every
/// other enabled input that sends 0xF8 drives its own engine-side timeline.
#[derive(Default)]
struct InputState {
    muted: HashSet<String>,
}

/// One core in the process's MIDI: its callbacks, and the ports it follows
/// the clock of.
struct Listener {
    host: Host,
    input: Arc<Mutex<InputState>>,
}

type Listeners = Mutex<Vec<Arc<Listener>>>;

/// The process's MIDI (docs/ENGINES.md): one OS client and one watcher,
/// shared by every core's handle and gone with the last. What a port sends
/// and what changes in the ports reach every core; which ports are open is
/// the process's, as the devices are. The first core's app name names the
/// client.
struct ProcessMidi {
    // Declared first so it drops first: stopping the watcher's thread before the
    // rest tears down guarantees no refresh runs against half-dropped state.
    _watcher: crate::watcher::Watcher,
    io: Arc<Mutex<MidiIo>>,
    listeners: Arc<Listeners>,
}

impl Drop for ProcessMidi {
    // The threads opening ports end here, before the fields drop: a host may
    // unload the module next. Joined with the lock let go, as they take it to
    // say what has opened.
    fn drop(&mut self) {
        let opening = self.io.lock().map(|mut io| io.finish()).unwrap_or_default();
        for thread in opening {
            let _ = thread.join();
        }
    }
}

static PROCESS: Mutex<Option<Weak<ProcessMidi>>> = Mutex::new(None);

/// The process's MIDI, started by the first core to ask, which is told what
/// starting it found.
fn process_midi(core: *mut ClockworkCore, client_name: String) -> Arc<ProcessMidi> {
    let mut held = PROCESS.lock().unwrap();
    if let Some(midi) = held.as_ref().and_then(Weak::upgrade) {
        return midi;
    }
    let listeners: Arc<Listeners> = Arc::new(Mutex::new(Vec::new()));

    // The input callback runs inside the OS MIDI stack's callback frame
    // (CoreMIDI read proc / WinRT handler), so it must never unwind. It holds
    // the list while it calls each core, so a core that leaves waits for it.
    let heard = listeners.clone();
    let on_input: InputCallback = Arc::new(move |norm: &str, raw: &str, ts: u64, when: u64, bytes: &[u8]| {
        no_unwind((), || handle_input(&heard.lock().unwrap(), norm, raw, ts, when, bytes));
    });
    let io = Arc::new(Mutex::new(MidiIo::new(core, client_name, on_input)));
    // Published so another subsystem can send through the same
    // connections rather than opening a second client — see
    // device::publish_shared. Weakly held there, so the last core's handle
    // still closes every port.
    crate::device::publish_shared(&io);

    // Native hot-swap: the OS device-change notification (WinRT DeviceWatcher /
    // CoreMIDI notify / ALSA announce) re-enumerates and diff-broadcasts
    // `/clockwork/midi/ports` directly — no JUCE, no audio-thread, no polling.
    let (watch_listeners, watch_io) = (listeners.clone(), io.clone());
    let on_change: crate::watcher::OnChange =
        Arc::new(move || no_unwind((), || refresh_and_broadcast(&watch_listeners, &watch_io)));
    // A port that opened after its verb returned: the ports are told again.
    let (late_listeners, late_io) = (listeners.clone(), Arc::downgrade(&io));
    io.lock().unwrap().on_late(Arc::new(move || {
        no_unwind((), || {
            if let Some(io) = late_io.upgrade() {
                broadcast_ports(&late_listeners, &io);
            }
        })
    }));
    let midi = Arc::new(ProcessMidi { _watcher: crate::watcher::Watcher::new(on_change), io, listeners });
    *held = Some(Arc::downgrade(&midi));
    midi
}

/// Every core's, under the list's lock: a core that leaves waits for it.
fn emit_all(listeners: &Listeners, kind: i32, osc: &[u8]) {
    for l in listeners.lock().unwrap().iter() {
        l.host.emit(kind, osc);
    }
}

/// The opaque handle the C++ side owns: one core's place in the process's
/// MIDI.
pub struct ClockworkMidi {
    me: Arc<Listener>,
    midi: Arc<ProcessMidi>,
}

impl Drop for ClockworkMidi {
    fn drop(&mut self) {
        // Out of the list under its lock, so once this returns no callback
        // reaches the core; the last handle then closes every port.
        self.midi.listeners.lock().unwrap().retain(|l| !Arc::ptr_eq(l, &self.me));
    }
}

/// Send now, or hand the platform the delay if the message is for later.
///
/// `when` on the verb replaces wrapping the whole message in
/// /clockwork/schedule: the timestamp belongs on the event. Where the platform
/// can hold it — an ALSA queue, a CoreMIDI packet timestamp — it does, and the
/// kernel's timer beats a thread of ours waking up to send "now".
///
/// A time already past sends immediately rather than being dropped: late is
/// better than silent, and the sink's `late` counter is where that is recorded.
fn send_at_or_now(io: &mut crate::device::MidiIo, port: &str, bytes: &[u8], when: u64) {
    match clockwork_osc::delay_until(clockwork_osc::Timetag::from_ntp(when)) {
        Some(delay) if io.schedules() => { io.send_at(port, bytes, delay); }
        _ => io.send(port, bytes),
    }
}

impl ClockworkMidi {
    fn handle(&self, cmd: OutCommand) {
        match cmd {
            OutCommand::Send { port, msg, when } => {
                let mut io = self.midi.io.lock().unwrap();
                // channel 0 is the "all channels" sentinel (wire channel -1):
                // fan a channel-voice message out to all 16 channels.
                if msg.channel() == Some(0) {
                    for ch in 1..=16 {
                        send_at_or_now(&mut io, &port, &msg.with_channel(ch).encode(), when);
                    }
                } else {
                    send_at_or_now(&mut io, &port, &msg.encode(), when);
                }
            }
            OutCommand::SendRaw { port, bytes, when } => {
                send_at_or_now(&mut self.midi.io.lock().unwrap(), &port, &bytes, when)
            }

            // One immediate clock pulse, for a caller that wants a single 0xF8.
            // Continuous-clock generation + transport + beat-bursts are owned by
            // the engine's ClockworkClock-timed MidiClockOut (C++), which
            // hands each tick straight to a sink carrying its own time —
            // those pulses do NOT come back through here.
            OutCommand::ClockTick { port } => self.midi.io.lock().unwrap().send(&port, &[0xF8]),
            // Per-port clock-follow toggle. Every enabled input is tracked by
            // default; this opts a port out (mute) or back in. Muting stops the
            // pulse feed so its engine-side timeline goes stale and is reclaimed.
            OutCommand::ClockSync { port, enabled } => {
                let mut is = self.me.input.lock().unwrap();
                if enabled {
                    is.muted.remove(&port);
                } else {
                    is.muted.insert(port);
                }
            }

            OutCommand::Enable { port, input, enabled } => {
                {
                    let mut io = self.midi.io.lock().unwrap();
                    if port == "*" {
                        io.enable_all(input, enabled);
                    } else if input {
                        io.enable_input(&port, enabled);
                    } else {
                        io.enable_output(&port, enabled);
                    }
                }
                self.push_ports();
            }
            OutCommand::Refresh => {
                self.midi.io.lock().unwrap().refresh();
                self.push_ports();
            }
            OutCommand::PortsList => self.reply_ports(),

            // Subscription is an egress-audience concern owned by the C++ boundary.
            OutCommand::Subscribe | OutCommand::Unsubscribe => {}
        }
    }

    fn reply_ports(&self) {
        let (ins, outs) = self.midi.io.lock().unwrap().port_lists();
        if let Ok(reply) = encode_ports_reply(&ins, &outs) {
            self.me.host.emit(EMIT_REPLY, &reply);
        }
    }

    // The ports are the process's, so every core is told.
    fn push_ports(&self) {
        broadcast_ports(&self.midi.listeners, &self.midi.io);
    }
}

fn broadcast_ports(listeners: &Listeners, io: &Mutex<MidiIo>) {
    let (ins, outs) = io.lock().unwrap().port_lists();
    if let Ok(ports) = encode_ports(&ins, &outs) {
        emit_all(listeners, EMIT_BROADCAST, &ports);
    }
}

/// Handle one inbound message (runs on midir's input thread) for every core.
/// `norm` is the normalised port handle (estimator key + /clockwork/midi/in
/// address + timeline key); `raw` is the friendly OS name passed through for
/// timeline labelling.
fn handle_input(listeners: &[Arc<Listener>], norm: &str, raw: &str, ts_us: u64, when: u64, bytes: &[u8]) {
    let msg = match MidiMessage::parse(bytes) {
        Some(m) => m,
        None => return,
    };
    // Opted out via /clockwork/midi/clock/sync: the port drives none of that
    // core's timelines.
    let follows = |l: &Listener| !l.input.lock().unwrap().muted.contains(norm);

    // Clock pulses feed each port's engine-side timeline (beat + tempo are
    // computed in ClockworkClock), so we just forward every 0xF8 with its OS
    // timestamp. They never enter the /clockwork/midi/in ring.
    if msg.is_clock_pulse() {
        for l in listeners.iter().filter(|l| follows(l)) {
            l.host.clock(norm, raw, ts_us);
        }
        return;
    }

    // Transport/position drives the originating port's timeline.
    if let Some(ev) = transport_event(&msg) {
        let (kind, beat) = transport_code(ev);
        for l in listeners.iter().filter(|l| follows(l)) {
            l.host.transport(norm, raw, kind, beat);
        }
    }

    // Everything else surfaces as a /clockwork/midi/in/* event for the
    // engine/clients, carrying the moment the OS stamped it, as on the web.
    // Written where it is to lie in each core's ring: nothing is built here.
    if let Some(room) = in_room(norm, &msg) {
        let write = |buf: &mut [u8]| write_in(buf, norm, &msg, when).and_then(Result::ok).map(<[u8]>::len);
        for l in listeners {
            event_with(l.host.event, l.host.ctx, room, &write);
        }
    }
}

fn transport_code(ev: TransportEvent) -> (i32, f64) {
    match ev {
        TransportEvent::Start => (TRANSPORT_START, 0.0),
        TransportEvent::Continue => (TRANSPORT_CONTINUE, -1.0),
        TransportEvent::Stop => (TRANSPORT_STOP, -1.0),
        TransportEvent::Position { .. } => (TRANSPORT_POSITION, ev.beat().unwrap_or(-1.0)),
    }
}

// ── C ABI ────────────────────────────────────────────────────────────────────

/// A core's place in the process's MIDI, which starts when no core holds it.
/// Returns an owning pointer (null on failure); free with
/// [`clockwork_midi_destroy`]. The callbacks and `ctx` must remain valid until then.
///
/// # Safety
/// `app_name` is a NUL-terminated C string or NULL.
#[no_mangle]
pub unsafe extern "C" fn clockwork_midi_create(
    core: *mut ClockworkCore,
    ctx: *mut c_void,
    emit: EmitFn,
    event: EventFn,
    clock: ClockFn,
    transport: TransportFn,
    app_name: *const std::ffi::c_char,
) -> *mut ClockworkMidi {
    no_unwind(std::ptr::null_mut(), || {
        // The OS MIDI registry client name other apps see; NULL/"" falls back.
        let client_name = if app_name.is_null() {
            String::new()
        } else {
            // SAFETY: NUL-terminated per the contract above; null was checked.
            unsafe { std::ffi::CStr::from_ptr(app_name) }
                .to_string_lossy()
                .into_owned()
        };
        let client_name = if client_name.is_empty() {
            "clockwork".to_string()
        } else {
            client_name
        };
        let me = Arc::new(Listener {
            host: Host { ctx, emit, event, clock, transport },
            input: Arc::new(Mutex::new(InputState::default())),
        });
        let midi = process_midi(core, client_name);
        midi.listeners.lock().unwrap().push(me.clone());
        Box::into_raw(Box::new(ClockworkMidi { me, midi }))
    })
}

/// Leave the process's MIDI; the last core's handle closes every port.
///
/// # Safety
/// `handle` is null or from [`clockwork_midi_create`], not yet destroyed,
/// and nothing uses it afterwards.
#[no_mangle]
pub unsafe extern "C" fn clockwork_midi_destroy(handle: *mut ClockworkMidi) {
    no_unwind((), || {
        if handle.is_null() {
            return;
        }
        // SAFETY: the box `clockwork_midi_create` leaked, freed once.
        drop(unsafe { Box::from_raw(handle) })
    })
}

/// One wire message from [`clockwork_midi_encode_out`]: the port it is for (`"*"` =
/// every open output), its bytes, and the time the verb itself named with a
/// trailing timetag (0 when it named none). Strings are not NUL-terminated;
/// all pointers are valid only during the call.
pub type EncodeOutFn = extern "C" fn(
    ctx: *mut c_void,
    port: *const u8, port_len: u32,
    bytes: *const u8, len: u32,
    when: clockwork_osc::Timetag,
);

/// Decode one `/clockwork/midi/out/*` send verb into the bytes it puts on the
/// wire, without sending them: `cb` is called once per message — a
/// channel-voice verb on channel 0 fans out to sixteen. Returns 1 when the
/// packet was a send verb (whether or not it produced anything), 0 when it was
/// anything else, which the caller should hand to [`clockwork_midi_handle_osc`].
///
/// This exists so the engine can put a note on the sink for its port instead
/// of sending it here: the sink keeps the note's TIME (a scheduled note is
/// released at its moment, not at the block it fired in) and the accounting
/// (`sent`/`scheduled`/`late`), and the encoding stays in one place.
///
/// # Safety
/// `data` is null or readable for `len` bytes; `cb` is called only during
/// this call, with `ctx`.
#[no_mangle]
pub unsafe extern "C" fn clockwork_midi_encode_out(
    data: *const u8,
    len: u32,
    ctx: *mut c_void,
    cb: EncodeOutFn,
) -> i32 {
    no_unwind(0, || {
        if data.is_null() {
            return 0;
        }
        // SAFETY: readable for `len` bytes, per the contract; null was refused.
        let bytes = unsafe { slice::from_raw_parts(data, len as usize) };
        let emit = |port: &str, wire: &[u8], when: u64| {
            cb(ctx, port.as_ptr(), port.len() as u32, wire.as_ptr(), wire.len() as u32,
               clockwork_osc::Timetag::from_ntp(when));
        };
        match decode_out(bytes) {
            Ok(OutCommand::Send { port, msg, when }) => {
                if msg.channel() == Some(0) {
                    for ch in 1..=16 {
                        emit(&port, &msg.with_channel(ch).encode(), when);
                    }
                } else {
                    emit(&port, &msg.encode(), when);
                }
                1
            }
            Ok(OutCommand::SendRaw { port, bytes, when }) => {
                emit(&port, &bytes, when);
                1
            }
            _ => 0,
        }
    })
}

/// Feed one decoded `/clockwork/midi/*` OSC packet (the C++ boundary forwards these off the
/// audio thread). Returns null when the packet was a verb and was taken, else
/// why it was refused, a static NUL-terminated string the caller answers with:
/// "unknown clockwork verb" or "malformed" ([`Refusal`]).
///
/// # Safety
/// `handle` is null or a live handle; `data` is null or readable for `len`
/// bytes.
#[no_mangle]
pub unsafe extern "C" fn clockwork_midi_handle_osc(handle: *mut ClockworkMidi, data: *const u8, len: u32) -> *const c_char {
    no_unwind(ptr::null(), || {
        if handle.is_null() || data.is_null() {
            return Refusal::Malformed.reason().as_ptr();
        }
        // SAFETY: a live handle and a readable byte string, per the contract;
        // nulls were refused above.
        let (me, bytes) = unsafe { (&*handle, slice::from_raw_parts(data, len as usize)) };
        match decode_out(bytes) {
            Ok(cmd) => {
                me.handle(cmd);
                ptr::null()
            }
            Err(refusal) => refusal.reason().as_ptr(),
        }
    })
}

/// Emit a fresh `/clockwork/midi/ports.reply` to the caller — used by the C++ boundary to send
/// a device snapshot to a newly-subscribed client.
///
/// # Safety
/// `handle` is null or a live handle.
#[no_mangle]
pub unsafe extern "C" fn clockwork_midi_emit_ports(handle: *mut ClockworkMidi) {
    no_unwind((), || {
        if handle.is_null() {
            return;
        }
        // SAFETY: a live handle, per the contract.
        let me = unsafe { &*handle };
        me.reply_ports()
    })
}

/// Re-enumerate devices and, only if the port list actually changed, broadcast
/// the updated `/clockwork/midi/ports` to subscribers. Shared by the C ABI [`clockwork_midi_refresh`]
/// and the native hot-swap [`crate::watcher::Watcher`]; the change check keeps a
/// device-event storm from spamming `/clockwork/midi/ports`.
fn refresh_and_broadcast(listeners: &Listeners, io: &Mutex<MidiIo>) {
    let updated = {
        let mut io = io.lock().unwrap();
        let before = io.port_lists();
        io.refresh();
        let after = io.port_lists();
        if after != before { Some(after) } else { None }
    };
    if let Some((ins, outs)) = updated {
        if let Ok(ports) = encode_ports(&ins, &outs) {
            emit_all(listeners, EMIT_BROADCAST, &ports);
        }
    }
}

/// Re-enumerate devices and, only if the port list actually changed, broadcast
/// the updated `/clockwork/midi/ports` to subscribers. Retained for the manual
/// `/clockwork/midi/refresh` boundary; native hot-swap is driven by the watcher (see
/// [`crate::watcher`]).
///
/// # Safety
/// `handle` is null or a live handle.
#[no_mangle]
pub unsafe extern "C" fn clockwork_midi_refresh(handle: *mut ClockworkMidi) {
    no_unwind((), || {
        if handle.is_null() {
            return;
        }
        // SAFETY: a live handle, per the contract.
        let me = unsafe { &*handle };
        refresh_and_broadcast(&me.midi.listeners, &me.midi.io)
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use clockwork_osc::wire::{self, Arg, Message};
    use std::sync::Mutex as StdMutex;

    // The test binary's allocator counts, for the test that an event is
    // delivered without allocating.
    #[global_allocator]
    static COUNTING: clockwork_corpus::counting::Counting = clockwork_corpus::counting::Counting;

    extern "C" fn no_emit(_: *mut c_void, _: i32, _: *const u8, _: u32) {}
    extern "C" fn no_clock(_: *mut c_void, _: *const u8, _: u32, _: *const u8, _: u32, _: u64) {}
    extern "C" fn no_transport(_: *mut c_void, _: *const u8, _: u32, _: *const u8, _: u32, _: i32, _: f64) {}

    /// The event `fill` writes into `room` bytes, as a host's ring would have it.
    fn filled(room: u32, fill: FillFn, fill_ctx: *mut c_void) -> Vec<u8> {
        let mut bytes = vec![0u8; room as usize];
        let wrote = fill(fill_ctx, bytes.as_mut_ptr(), room) as usize;
        bytes.truncate(wrote);
        bytes
    }

    // A host with a ring of its own: `ctx` is a `Ring`, which keeps each
    // event as it was written and the room it was given.
    #[derive(Default)]
    struct Ring {
        events: Vec<Vec<u8>>,
        rooms: Vec<u32>,
    }
    extern "C" fn into_ring(ctx: *mut c_void, room: u32, fill: FillFn, fill_ctx: *mut c_void) {
        // SAFETY: the Mutex<Ring> the test made its listener with, alive for the test.
        let ring = unsafe { &*ctx.cast::<StdMutex<Ring>>() };
        let event = filled(room, fill, fill_ctx);
        let mut ring = ring.lock().unwrap();
        ring.events.push(event);
        ring.rooms.push(room);
    }
    fn listener(ring: &StdMutex<Ring>, event: EventFn) -> Arc<Listener> {
        Arc::new(Listener {
            host: Host { ctx: ptr::from_ref(ring).cast_mut().cast(), emit: no_emit, event, clock: no_clock, transport: no_transport },
            input: Arc::new(Mutex::new(InputState::default())),
        })
    }

    #[test]
    fn an_event_carries_the_moment_the_os_stamped_it() {
        // The web stamps each event with when it arrived; natively the OS
        // stamps it at the system boundary, and that stamp rides on the event
        // as its trailing timetag, so a client reads one shape on every host.
        let ring = StdMutex::new(Ring::default());
        let when = 0xE000_0000_8000_0000u64;
        handle_input(&[listener(&ring, into_ring)], "keys", "Keys", 1_000_000, when, &[0x90, 60, 100]);
        let sent = &ring.lock().unwrap().events;
        assert_eq!(sent.len(), 1);
        let m = Message::parse(&sent[0]).unwrap();
        assert_eq!(m.address(), clockwork_osc::clockwork_sys!("midi/in/note_on"));
        assert_eq!(m.args().last(), Some(Arg::TimeTag(clockwork_osc::Timetag::from_ntp(when))));
    }

    // What a port sent is written into the room the host reserves, and is
    // there what `encode_in_at` makes of the same message: channel messages,
    // a sysex of any length, with a moment and without.
    #[test]
    fn an_event_is_written_into_the_hosts_room_as_the_message_it_is() {
        let long_sysex: Vec<u8> = std::iter::once(0xF0).chain((0..300).map(|i| (i % 128) as u8)).chain([0xF7]).collect();
        let wires: [&[u8]; 6] = [&[0x90, 60, 100], &[0x81, 60, 0], &[0xB2, 7, 127], &[0xE0, 0, 64], &[0xFA], &long_sysex];
        for wire in wires {
            for when in [0u64, 0xE000_0000_8000_0000] {
                let ring = StdMutex::new(Ring::default());
                handle_input(&[listener(&ring, into_ring)], "keys", "Keys", 0, when, wire);
                let ring = ring.lock().unwrap();
                let msg = MidiMessage::parse(wire).unwrap();
                let made = crate::schema::encode_in_at("keys", &msg, when).unwrap().unwrap();
                assert_eq!(ring.events, [made], "{wire:02x?} at {when}");
                assert_eq!(ring.rooms, [in_room("keys", &msg).unwrap() as u32]);
            }
        }
    }

    // A clock pulse is no event, and a port name that cannot be written
    // leaves none: the host is asked for no room, or its room is left unused.
    #[test]
    fn what_is_no_event_leaves_none() {
        let ring = StdMutex::new(Ring::default());
        handle_input(&[listener(&ring, into_ring)], "keys", "Keys", 0, 0, &[0xF8]);
        assert!(ring.lock().unwrap().rooms.is_empty(), "a clock pulse asks for no room");
        handle_input(&[listener(&ring, into_ring)], "ke\0ys", "Keys", 0, 0, &[0x90, 60, 100]);
        assert_eq!(ring.lock().unwrap().events, [Vec::<u8>::new()], "a name with a NUL in it writes nothing");
    }

    // The fill may be run again by the host (a second ring, a line for the
    // log) and writes the same bytes; given less room than it asked for, it
    // writes nothing.
    #[test]
    fn the_fill_writes_the_same_bytes_each_time_and_nothing_into_too_little_room() {
        static SEEN: StdMutex<Vec<Vec<u8>>> = StdMutex::new(Vec::new());
        extern "C" fn thrice(_: *mut c_void, room: u32, fill: FillFn, fill_ctx: *mut c_void) {
            let mut seen = SEEN.lock().unwrap();
            seen.push(filled(room, fill, fill_ctx));
            seen.push(filled(room, fill, fill_ctx));
            seen.push(filled(room - 4, fill, fill_ctx));
        }
        let ring = StdMutex::new(Ring::default());
        handle_input(&[listener(&ring, thrice)], "keys", "Keys", 0, 7, &[0x90, 60, 100]);
        let seen = SEEN.lock().unwrap();
        assert!(!seen[0].is_empty());
        assert_eq!(seen[0], seen[1]);
        assert!(seen[2].is_empty());
    }

    // The system's MIDI thread must not allocate, and delivering what a port
    // sent to every core allocates nothing: counted, by an allocator shown
    // to count.
    #[test]
    fn delivering_an_event_allocates_nothing() {
        use clockwork_corpus::counting::allocations_in;
        static WROTE: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);
        extern "C" fn into_the_stack(_: *mut c_void, room: u32, fill: FillFn, fill_ctx: *mut c_void) {
            let mut ring = [0u8; 256];
            assert!(room as usize <= ring.len());
            WROTE.fetch_add(fill(fill_ctx, ring.as_mut_ptr(), room) as usize, std::sync::atomic::Ordering::Relaxed);
        }
        let ring = StdMutex::new(Ring::default());
        let cores = [listener(&ring, into_the_stack), listener(&ring, into_the_stack)];
        assert!(clockwork_corpus::counting::counts(), "the allocator counts");

        // A std mutex on macOS is made the first time it is locked; each
        // core's is locked here first, as a port's first transport message
        // would lock it.
        for core in &cores {
            drop(core.input.lock().unwrap());
        }
        let when = 0xE000_0000_8000_0000;
        for wire in [&[0x90u8, 60, 100][..], &[0x80, 60, 0], &[0xB0, 7, 127], &[0xE3, 0, 64], &[0xFA], &[0xF2, 0, 1]] {
            let counted = allocations_in(|| handle_input(&cores, "keys", "Keys", 0, when, wire));
            assert_eq!(counted, 0, "{wire:02x?}");
        }
        // A sysex is the exception, and not in its delivery: reading it
        // (MidiMessage::parse) keeps its bytes, once, however many cores hear it.
        let counted = allocations_in(|| handle_input(&cores, "keys", "Keys", 0, when, &[0xF0, 1, 2, 3, 0xF7]));
        assert_eq!(counted, 1);
        assert!(WROTE.load(std::sync::atomic::Ordering::Relaxed) > 7 * 2 * 40, "and the events were written");
    }

    // What each core's handle was told, by core.
    static HEARD: StdMutex<Vec<(usize, Vec<u8>)>> = StdMutex::new(Vec::new());

    extern "C" fn heard_by(ctx: *mut c_void, _: i32, osc: *const u8, len: u32) {
        // SAFETY: the bytes Host::emit hands over, for this call.
        let bytes = unsafe { slice::from_raw_parts(osc, len as usize) };
        HEARD.lock().unwrap().push((ctx as usize, bytes.to_vec()));
    }

    extern "C" fn event_heard_by(ctx: *mut c_void, room: u32, fill: FillFn, fill_ctx: *mut c_void) {
        HEARD.lock().unwrap().push((ctx as usize, filled(room, fill, fill_ctx)));
    }

    fn heard(core: usize, addr: &str) -> usize {
        HEARD.lock().unwrap().iter().filter(|(c, b)| *c == core && Message::parse(b).is_ok_and(|m| m.address() == addr)).count()
    }

    // The process's MIDI is every core's (docs/ENGINES.md, suspect 9):
    // one OS client, what a port sends and what changes in the ports reach
    // every core, and the client stays while any core holds it.
    #[test]
    fn every_core_hears_the_process_midi_and_it_stays_while_any_core_does() {
        HEARD.lock().unwrap().clear();
        // SAFETY: callbacks that outlive the handles, and no app name.
        let make = |core: usize| unsafe { clockwork_midi_create(ptr::null_mut(), ptr::without_provenance_mut(core), heard_by, event_heard_by, no_clock, no_transport, ptr::null()) };
        let (a, b) = (make(1), make(2));
        assert!(!a.is_null() && !b.is_null());

        crate::device::shared().unwrap().lock().unwrap().hear("keys", "Keys", 0, 0, &[0x90, 60, 100]);
        let note_on = clockwork_osc::clockwork_sys!("midi/in/note_on");
        assert_eq!((heard(1, note_on), heard(2, note_on)), (1, 1), "a note from a port reaches every core");

        // Closing no input at all still says what the ports are, to every core.
        let mut buf = [0u8; 64];
        let close = wire::message(&mut buf, clockwork_osc::clockwork_sys!("midi/in/enable"), |w| w.str("*")?.int(0).map(drop)).unwrap();
        // SAFETY: a live handle and a readable packet.
        assert!(unsafe { clockwork_midi_handle_osc(a, close.as_ptr(), close.len() as u32) }.is_null());
        // Read while no delivery is under way: a device plugged in tells
        // every core at once, at any time.
        let ports = clockwork_osc::clockwork_sys!("midi/ports");
        let (one, two) = {
            // SAFETY: a live handle. as_ref, not &*a: it gives None for a null pointer (clockwork_midi_create
            // returns null if it panics), so a null is refused here instead of dereferenced.
            let _quiet = unsafe { a.as_ref() }.expect("a live handle").midi.listeners.lock().unwrap();
            (heard(1, ports), heard(2, ports))
        };
        assert!(one >= 1 && one == two, "a change in the ports reaches every core: {one}, {two}");

        // SAFETY: each handle destroyed once, and not used after.
        unsafe { clockwork_midi_destroy(b) };
        assert!(crate::device::shared().is_some(), "a core still holds the process's MIDI");
        // SAFETY: as above.
        unsafe { clockwork_midi_destroy(a) };
        assert!(crate::device::shared().is_none(), "the last core took it with it");
    }
}
