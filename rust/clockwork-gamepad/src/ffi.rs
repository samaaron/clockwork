// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron
//! Native C ABI for the gamepad subsystem — the boundary the C++ engine links
//! against (via the `clockwork-native` umbrella staticlib).
//!
//! Each core's engine creates a registration, supplying one host callback, and
//! feeds it decoded-from-the-wire `/clockwork/gamepad/*` OSC via
//! [`clockwork_gamepad_handle_osc`].
//! Translated `/clockwork/gamepad/in/*` events and `/clockwork/gamepad/devices` pushes flow back
//! through the `emit` callback, which may fire on the poll thread — the
//! engine's implementation must be thread-safe (it is: the egress ring).
//!
//! The device IO (see [`crate::backend`]) is **process-global**: one poll
//! thread and one device context for every core in the process. Instances are
//! host registrations, one per core (docs/ENGINES.md): create adds the core's
//! callback and destroy removes it. The pads are the process's, and what they
//! say reaches every core registered; which of them a core hears is that
//! core's own ([`Registry`], one each), so one engine muting a pad leaves every
//! other engine in the process hearing it. Destroy synchronises on the
//! registrations' lock, so no callback fires after it returns.
//!
//! The poll thread runs only while a core is registered. The first core to
//! register starts it, and when the last leaves, `clockwork_gamepad_destroy`
//! stops it and waits for it to end before returning. A host that has closed
//! its engines therefore has no thread of this crate's left running, and may
//! unload the module: a plugin's host does. Before this the thread ran for the
//! life of the process, and in a plugin it was still running when the host
//! unloaded the module (pluginval on Windows, 3 December 2026). What a backend
//! itself leaves running is said in its own file: nothing on Windows and
//! macOS; on Linux gilrs keeps a hotplug thread that cannot be stopped.
//!
//! Replies (`/clockwork/gamepad/devices.reply`) are emitted synchronously inside
//! [`clockwork_gamepad_handle_osc`] on the caller's thread, while the engine's
//! token still identifies the caller.

use std::ffi::{c_char, c_void};
use std::ptr;
use std::slice;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{channel, Sender};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::Duration;

use crate::backend::GamepadIo;
use crate::io::{Answer, Out, Registry, Told};
use crate::pads::Pads;
use crate::schema::{decode_out, encode_devices, OutCommand};
// The callbacks' shapes (emit for `/clockwork/gamepad/devices*` packets, event
// for `/clockwork/gamepad/in/*`), kind codes and panic fence: shared across
// the subsystem C ABIs — see clockwork_osc::ffi.
pub use clockwork_osc::ffi::{event_with, no_unwind, EmitFn, EventFn, FillFn, EMIT_BROADCAST, EMIT_REPLY};
use clockwork_osc::Refusal;

/// A core's registration: its callbacks and their opaque context, and which
/// pads it hears. Send/Sync so the poll thread can hold it.
struct Host {
    ctx: *mut c_void,
    emit: EmitFn,
    event: EventFn,
    /// The pads as this core has them: a row for each, and whether it is muted.
    heard: Mutex<Registry>,
}
// SAFETY: `ctx` is an opaque token this crate never dereferences, only hands
// back to the callbacks, and the C++ engine's contract is that it outlives
// the instance and the callbacks are thread-safe; fn pointers are Send + Sync.
unsafe impl Send for Host {}
// SAFETY: as above.
unsafe impl Sync for Host {}

impl Host {
    /// A registration that knows the pads there are now, each as a pad that has
    /// just arrived is: heard.
    fn new(ctx: *mut c_void, emit: EmitFn, event: EventFn, pads: &[String]) -> Host {
        let mut heard = Registry::default();
        for handle in pads {
            heard.connect(handle);
        }
        Host { ctx, emit, event, heard: Mutex::new(heard) }
    }

    fn emit(&self, kind: i32, osc: &[u8]) {
        (self.emit)(self.ctx, kind, osc.as_ptr(), osc.len() as u32);
    }

    /// `/clockwork/gamepad/devices`: the pads as this core has them, to everyone
    /// it tells.
    fn push_devices(&self) {
        let rows = self.heard.lock().unwrap().snapshot();
        if let Ok(devices) = encode_devices(&rows) {
            self.emit(EMIT_BROADCAST, &devices);
        }
    }
}

/// Who is told what the pads say: every core's registration, and the handles
/// of the pads there are now, in the order they arrived, which is what a core
/// that registers later starts from. With no core registered the poll thread
/// parks and events are discarded.
#[derive(Default)]
struct Listeners {
    hosts: Vec<Arc<Host>>,
    pads: Vec<String>,
}

/// The process-global subsystem: the cores registered, and the poll thread
/// while there is one.
struct Global {
    listeners: Arc<Mutex<Listeners>>,
    /// The poll thread, from the first core registering until the last leaves.
    /// Its lock is held across a start and across a stop, so a core that
    /// registers while the last one is leaving waits for the old thread to end
    /// and then gets a new one. Taken before the registrations' lock, never
    /// after it.
    poll: Mutex<Option<Poll>>,
}

/// The poll thread: where rumble commands are sent to reach it, how it is
/// told to stop, and its handle to wait on.
struct Poll {
    tx: Sender<OutCommand>,
    stop: Arc<AtomicBool>,
    thread: std::thread::JoinHandle<()>,
}

/// The poll thread's pace: the most a pad's event waits to be read. Well
/// under an audio buffer.
const POLL_PACE: Duration = Duration::from_millis(4);

static GLOBAL: OnceLock<Global> = OnceLock::new();

fn global() -> &'static Global {
    GLOBAL.get_or_init(|| Global { listeners: Arc::default(), poll: Mutex::new(None) })
}

/// Starts the poll thread. None when the system would not start one: there
/// are then no pads, as when a backend cannot start.
fn start_poll(listeners: &Arc<Mutex<Listeners>>) -> Option<Poll> {
    let (tx, rx) = channel();
    let stop = Arc::new(AtomicBool::new(false));
    let (thread_listeners, thread_stop) = (listeners.clone(), stop.clone());
    #[cfg(test)]
    tests::POLL_THREADS.fetch_add(1, Ordering::AcqRel);
    let thread = std::thread::Builder::new().name("clockwork-gamepad".into()).spawn(move || {
        // The loop body must never unwind into the OS thread shim.
        no_unwind((), || poll_loop(thread_listeners, rx, thread_stop));
        #[cfg(test)]
        tests::POLL_THREADS.fetch_sub(1, Ordering::AcqRel);
    });
    #[cfg(test)]
    if thread.is_err() {
        tests::POLL_THREADS.fetch_sub(1, Ordering::AcqRel);
    }
    Some(Poll { tx, stop, thread: thread.ok()? })
}

/// One thing the pads said, to every core: each is told what its own registry
/// says it is to be told ([`Registry::told`]), which keeps that core's rows
/// and its mute. Held under the registrations' lock: a core that leaves waits
/// for it, and one that arrives starts from the pads as they are after it.
fn deliver(listeners: &Mutex<Listeners>, out: &Out) {
    let mut listeners = listeners.lock().unwrap();
    match out {
        Out::Arrived { handle } => listeners.pads.push(handle.clone()),
        Out::Left { handle } => listeners.pads.retain(|pad| pad != handle),
        Out::Button { .. } | Out::Axis { .. } => {}
    }
    let write = |buf: &mut [u8]| out.write(buf).and_then(Result::ok).map(<[u8]>::len);
    for host in &listeners.hosts {
        let told = host.heard.lock().unwrap().told(out);
        match (told, out.room()) {
            // A button or an axis: written where it is to lie in the core's ring.
            (Told::Event, Some(room)) => event_with(host.event, host.ctx, room, &write),
            (Told::Devices, _) => host.push_devices(),
            (Told::Event, None) | (Told::Nothing, _) => {}
        }
    }
}

/// The opaque handle the C++ side owns: a core's registration against the
/// global subsystem carrying the engine's callback (also used directly for
/// the synchronous replies).
pub struct ClockworkGamepad {
    host: Arc<Host>,
}

impl ClockworkGamepad {
    /// A verb this core's client sent. What it comes to is the registry's to
    /// say, as on every host ([`Registry::answer`]); here it is sent on. The
    /// core's rows are its own, so only it is told of a change to them.
    fn handle(&self, cmd: OutCommand) {
        let answer = self.host.heard.lock().unwrap().answer(cmd);
        match answer {
            Answer::Reply(reply) => self.host.emit(EMIT_REPLY, &reply),
            Answer::Devices(devices) => self.host.emit(EMIT_BROADCAST, &devices),
            // Rumble needs the backend's device context: hop to the poll thread.
            Answer::ForPads(cmd) => {
                if let Some(poll) = global().poll.lock().unwrap().as_ref() {
                    let _ = poll.tx.send(cmd);
                }
            }
            Answer::Nothing => {}
        }
    }
}

/// The poll-thread body, until `stop` is set: drain backend events → emit to
/// every registered core, run rumble commands, expire rumble deadlines.
/// Emission holds the registrations' lock, so `clockwork_gamepad_destroy`'s
/// removal strictly orders against any in-flight callback. As it ends, the
/// pads it said had arrived are said to have left, so a core that registers
/// later starts from the pads the next poll thread finds.
fn poll_loop(listeners: Arc<Mutex<Listeners>>, rx: std::sync::mpsc::Receiver<OutCommand>, stop: Arc<AtomicBool>) {
    let mut io = match GamepadIo::open() {
        Ok(io) => io,
        Err(_) => return, // no backend (rare): there are no pads
    };
    let mut here: Vec<String> = Vec::new();
    while !stop.load(Ordering::Acquire) {
        for out in io.poll(POLL_PACE) {
            match &out {
                Out::Arrived { handle } => here.push(handle.clone()),
                Out::Left { handle } => here.retain(|pad| pad != handle),
                Out::Button { .. } | Out::Axis { .. } => {}
            }
            deliver(&listeners, &out);
        }
        for cmd in rx.try_iter() {
            match cmd {
                OutCommand::Rumble { pad, strong, weak, duration_ms } => {
                    io.rumble(&pad, strong, weak, duration_ms);
                }
                OutCommand::RumbleStop { pad } => io.rumble_stop(&pad),
                _ => {} // only rumble verbs are forwarded here
            }
        }
        io.expire_rumble();
    }
    for handle in here {
        deliver(&listeners, &Out::Left { handle });
    }
    io.close();
}

// ── C ABI ────────────────────────────────────────────────────────────────────

/// Register a core with the gamepad subsystem: adds its callbacks to the cores told
/// what the pads say, and starts the poll thread when it is the first.
/// Returns an owning pointer (null on failure); free with
/// [`clockwork_gamepad_destroy`]. `ctx` and the callbacks must remain valid
/// until then.
#[no_mangle]
pub extern "C" fn clockwork_gamepad_create(ctx: *mut c_void, emit: EmitFn, event: EventFn) -> *mut ClockworkGamepad {
    no_unwind(std::ptr::null_mut(), || {
        let g = global();
        let mut poll = g.poll.lock().unwrap();
        // Registered under the lock the pads are told under, so the core starts
        // from the pads there are and misses nothing said after.
        let mut listeners = g.listeners.lock().unwrap();
        let host = Arc::new(Host::new(ctx, emit, event, &listeners.pads));
        listeners.hosts.push(host.clone());
        drop(listeners);
        if poll.is_none() {
            *poll = start_poll(&g.listeners);
        }
        Box::into_raw(Box::new(ClockworkGamepad { host }))
    })
}

/// Remove the core's registration. Once this returns no further callbacks
/// reach the core (removal synchronises on the emission lock). The last
/// core's also stops the poll thread and waits for it to end, which takes up
/// to a poll's pace: rumble stops with it, and no thread of this crate's is
/// left running.
///
/// # Safety
/// `handle` is null or from `clockwork_gamepad_create`, not yet destroyed,
/// and nothing uses it afterwards.
#[no_mangle]
pub unsafe extern "C" fn clockwork_gamepad_destroy(handle: *mut ClockworkGamepad) {
    no_unwind((), || {
        if handle.is_null() {
            return;
        }
        // SAFETY: the box `clockwork_gamepad_create` leaked, freed once.
        let me = unsafe { Box::from_raw(handle) };
        let g = global();
        let mut poll = g.poll.lock().unwrap();
        let mut listeners = g.listeners.lock().unwrap();
        listeners.hosts.retain(|h| !Arc::ptr_eq(h, &me.host));
        let last = listeners.hosts.is_empty();
        // Let go before the wait below: the poll thread takes this lock to
        // tell the cores what the pads say.
        drop(listeners);
        if last {
            if let Some(poll) = poll.take() {
                poll.stop.store(true, Ordering::Release);
                let _ = poll.thread.join();
            }
        }
    })
}

/// Feed one decoded `/clockwork/gamepad/*` OSC packet (the C++ boundary forwards these off
/// the audio thread). Returns null when the packet was a verb and was taken,
/// else why it was refused, a static NUL-terminated string the caller answers
/// with: "unknown clockwork verb" or "malformed" ([`Refusal`]).
///
/// # Safety
/// `handle` is null or a live handle; `data` is null or readable for `len`
/// bytes.
#[no_mangle]
pub unsafe extern "C" fn clockwork_gamepad_handle_osc(handle: *mut ClockworkGamepad, data: *const u8, len: u32) -> *const c_char {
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

// ── Scripted pads ────────────────────────────────────────────────────────────
//
// A pad that is no device: a program says what it does. It goes through
// everything a device's pad does from the reading on ([`Pads`], then
// [`deliver`]) and reaches every core registered, on the caller's thread and
// at the moment the caller gives, so what a core is told of it is exact. What
// a test presses: no hardware, and no clock but the one it is given.
//
// A scripted pad's handle is unique among scripted pads. Give it a name no
// device has.

/// The scripted pads there are, by the id each was given.
static SCRIPTED: Mutex<(u32, Pads<u32>)> = Mutex::new((0, Pads::new()));

/// What the scripted pads say when `say` has told them something, to every
/// core. The lock on them is held across the telling, so two callers' words
/// reach the cores in one order.
fn scripted(say: impl FnOnce(&mut u32, &mut Pads<u32>, &mut Vec<Out>)) {
    let mut scripted = SCRIPTED.lock().unwrap();
    let (last, pads) = &mut *scripted;
    let mut out = Vec::new();
    say(last, pads, &mut out);
    let listeners = &global().listeners;
    for one in &out {
        deliver(listeners, one);
    }
}

/// A scripted pad arrives, named `name`: every core is told, as of a device's
/// pad. Returns its id, for the calls below; 0 for a name that cannot be read.
///
/// # Safety
/// `name` is null or a NUL-terminated string.
#[no_mangle]
pub unsafe extern "C" fn clockwork_gamepad_scripted_arrive(name: *const c_char) -> u32 {
    no_unwind(0, || {
        if name.is_null() {
            return 0;
        }
        // SAFETY: a NUL-terminated string, per the contract; null was refused above.
        let Ok(name) = unsafe { std::ffi::CStr::from_ptr(name) }.to_str() else { return 0 };
        let mut id = 0;
        scripted(|last, pads, out| {
            *last += 1;
            id = *last;
            pads.connect(id, name, (), out);
        });
        id
    })
}

/// The scripted pad `id` reads button `button` (an index into the canonical
/// names, [`crate::state`]) as `pressed` at `value`, at the OSC time `when`.
/// Only a change is told. Nothing for an id that is no pad.
#[no_mangle]
pub extern "C" fn clockwork_gamepad_scripted_button(id: u32, button: u32, pressed: i32, value: f32, when: u64) {
    no_unwind((), || scripted(|_, pads, out| pads.read(&id, || when, out, |(), r| r.button(button as usize, pressed != 0, value))))
}

/// The scripted pad `id` reads axis `axis` at `value`, at the OSC time `when`.
#[no_mangle]
pub extern "C" fn clockwork_gamepad_scripted_axis(id: u32, axis: u32, value: f32, when: u64) {
    no_unwind((), || scripted(|_, pads, out| pads.read(&id, || when, out, |(), r| r.axis(axis as usize, value))))
}

/// The scripted pad `id` leaves at the OSC time `when`: what it held is let
/// go, then every core is told it has gone.
#[no_mangle]
pub extern "C" fn clockwork_gamepad_scripted_leave(id: u32, when: u64) {
    no_unwind((), || {
        scripted(|_, pads, out| {
            pads.disconnect(&id, when, out);
        })
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use clockwork_osc::clockwork_sys;
    use clockwork_osc::wire::{self, Message};

    // What each core's registration was told, by core.
    static HEARD: Mutex<Vec<(usize, Vec<u8>)>> = Mutex::new(Vec::new());

    // Held by a test that registers with the process's own subsystem: whether
    // its poll thread runs is one fact for the whole process.
    static REGISTERING: Mutex<()> = Mutex::new(());

    // The poll threads started and not yet ended: counted up as one is started
    // and down by the thread itself as its last act.
    pub(super) static POLL_THREADS: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);

    // Whether a poll thread is running: the subsystem holds one, and it has not ended.
    fn poll_thread_runs() -> bool {
        let held = global().poll.lock().unwrap().is_some();
        let running = POLL_THREADS.load(Ordering::Acquire);
        assert_eq!(running, usize::from(held), "the subsystem holds a poll thread exactly when one is running");
        held
    }

    extern "C" fn heard_by(ctx: *mut c_void, _: i32, osc: *const u8, len: u32) {
        // SAFETY: the bytes Host::emit hands over, for this call.
        let bytes = unsafe { slice::from_raw_parts(osc, len as usize) };
        HEARD.lock().unwrap().push((ctx as usize, bytes.to_vec()));
    }

    extern "C" fn event_heard_by(ctx: *mut c_void, room: u32, fill: FillFn, fill_ctx: *mut c_void) {
        let mut bytes = vec![0u8; room as usize];
        let wrote = fill(fill_ctx, bytes.as_mut_ptr(), room) as usize;
        bytes.truncate(wrote);
        HEARD.lock().unwrap().push((ctx as usize, bytes));
    }

    fn heard(core: usize, addr: &str) -> usize {
        HEARD.lock().unwrap().iter().filter(|(c, b)| *c == core && Message::parse(b).is_ok_and(|m| m.address() == addr)).count()
    }

    // Two cores' counts, read while no delivery is under way: the poll thread
    // tells every core at once, and may (a pad plugged in) at any time.
    fn counts(one: usize, two: usize, addr: &str) -> (usize, usize) {
        let _quiet = global().listeners.lock().unwrap();
        (heard(one, addr), heard(two, addr))
    }

    fn refresh(from: *mut ClockworkGamepad) {
        let mut buf = [0u8; 64];
        let verb = wire::message(&mut buf, clockwork_sys!("gamepad/refresh"), |_| Ok(())).unwrap();
        // SAFETY: a live handle and a readable packet.
        assert!(unsafe { clockwork_gamepad_handle_osc(from, verb.as_ptr(), verb.len() as u32) }.is_null());
    }

    // The process's gamepads are every core's (docs/ENGINES.md, suspect
    // 9): what they say reaches every core registered, a core is told its own
    // pads when it asks, and a core leaving leaves the others registered.
    #[test]
    fn every_core_hears_the_process_gamepads_and_one_leaving_leaves_the_others() {
        let _one_at_a_time = REGISTERING.lock().unwrap();
        // The tally is the module's, and the tests run at once: each counts its
        // own cores only, and none clears it.
        let (a, b) = (clockwork_gamepad_create(ptr::without_provenance_mut(1), heard_by, event_heard_by), clockwork_gamepad_create(ptr::without_provenance_mut(2), heard_by, event_heard_by));
        assert!(!a.is_null() && !b.is_null());
        let (devices, button) = (clockwork_sys!("gamepad/devices"), clockwork_sys!("gamepad/in/button"));

        // a pad arriving in the process, and what it then says, reach both
        let (one, two) = counts(1, 2, devices);
        deliver(&global().listeners, &Out::Arrived { handle: "a pad for this test".into() });
        deliver(&global().listeners, &press("a pad for this test"));
        assert_eq!(counts(1, 2, devices), (one + 1, two + 1), "its arriving is told to every core");
        assert_eq!(counts(1, 2, button), (1, 1), "and so is what it says");

        // a refresh is one core asking for its pads again: the other is not told
        let (one, two) = counts(1, 2, devices);
        refresh(a);
        assert_eq!(counts(1, 2, devices), (one + 1, two));

        // SAFETY: destroyed once, and not used after.
        unsafe { clockwork_gamepad_destroy(b) };
        let (one, gone) = counts(1, 2, button);
        deliver(&global().listeners, &press("a pad for this test"));
        assert_eq!(counts(1, 2, button), (one + 1, gone), "the core still registered still hears; the one that left hears nothing more");
        let (told, _) = counts(1, 2, devices);
        deliver(&global().listeners, &Out::Left { handle: "a pad for this test".into() });
        assert_eq!(counts(1, 2, devices), (told + 1, two), "and so with the pad leaving");
        // SAFETY: as above.
        unsafe { clockwork_gamepad_destroy(a) };
    }

    // A host that has closed its engines must be able to unload the module, so
    // no thread of this crate's may be left: the poll thread starts with the
    // first core, runs while any core is registered, and has ended by the time
    // the last core's destroy returns. A core that registers after that gets a
    // new one.
    #[test]
    fn the_poll_thread_runs_only_while_a_core_is_registered() {
        let _one_at_a_time = REGISTERING.lock().unwrap();
        assert!(!poll_thread_runs(), "no core is registered yet");
        let a = clockwork_gamepad_create(ptr::without_provenance_mut(11), heard_by, event_heard_by);
        assert!(poll_thread_runs(), "the first core starts it");
        let thread = global().poll.lock().unwrap().as_ref().map(|poll| poll.thread.thread().id());
        let b = clockwork_gamepad_create(ptr::without_provenance_mut(12), heard_by, event_heard_by);
        assert_eq!(global().poll.lock().unwrap().as_ref().map(|poll| poll.thread.thread().id()), thread, "a second core shares it");
        // SAFETY: destroyed once, and not used after.
        unsafe { clockwork_gamepad_destroy(a) };
        assert!(poll_thread_runs(), "a core is still registered");
        // SAFETY: as above.
        unsafe { clockwork_gamepad_destroy(b) };
        assert!(!poll_thread_runs(), "the last core's destroy stopped it and waited for it");

        // and it starts again for the next core, any number of times
        for round in 0..5 {
            let c = clockwork_gamepad_create(ptr::without_provenance_mut(13), heard_by, event_heard_by);
            assert!(poll_thread_runs(), "round {round}");
            // SAFETY: as above.
            unsafe { clockwork_gamepad_destroy(c) };
            assert!(!poll_thread_runs(), "round {round}");
        }
    }

    // The cores a delivery is made to, each a registration with rows of its own.
    fn listening(cores: &[usize]) -> (Mutex<Listeners>, Vec<Arc<Host>>) {
        let hosts: Vec<Arc<Host>> = cores.iter().map(|core| Arc::new(Host::new(ptr::without_provenance_mut(*core), heard_by, event_heard_by, &[]))).collect();
        (Mutex::new(Listeners { hosts: hosts.clone(), pads: Vec::new() }), hosts)
    }
    fn press(pad: &str) -> Out {
        Out::from_pad_event(pad, crate::PadEvent::Button { idx: 0, pressed: true, value: 1.0, edge: crate::Edge::Press }, 0)
    }
    fn rows(host: &Host) -> Vec<(String, bool)> {
        host.heard.lock().unwrap().snapshot()
    }

    // What the poll thread hears from a pad, through the same delivery.
    #[test]
    fn a_pad_is_heard_by_every_core_registered() {
        let (listeners, hosts) = listening(&[11, 12]);
        let button = clockwork_sys!("gamepad/in/button");
        deliver(&listeners, &Out::Arrived { handle: "pad".into() });
        deliver(&listeners, &press("pad"));
        assert_eq!((heard(11, button), heard(12, button)), (1, 1));
        listeners.lock().unwrap().hosts.retain(|h| Arc::ptr_eq(h, &hosts[0]));
        deliver(&listeners, &press("pad"));
        assert_eq!((heard(11, button), heard(12, button)), (2, 1));
    }

    // Each core has rows of its own for the pads there are, kept in the one
    // delivery: a pad arriving gets its row and the core is told, a muted pad's
    // events are not told to the core that muted it, and a pad leaving loses its
    // row.
    #[test]
    fn the_delivery_keeps_each_cores_rows_and_tells_it_no_muted_pads_events() {
        let (listeners, hosts) = listening(&[21]);
        let (button, devices) = (clockwork_sys!("gamepad/in/button"), clockwork_sys!("gamepad/devices"));

        // a pad no one has said has arrived is not told
        deliver(&listeners, &press("pad"));
        assert_eq!(heard(21, button), 0);

        deliver(&listeners, &Out::Arrived { handle: "pad".into() });
        assert_eq!(rows(&hosts[0]), [("pad".to_string(), true)]);
        assert_eq!(listeners.lock().unwrap().pads, ["pad"]);
        assert_eq!(heard(21, devices), 1);
        deliver(&listeners, &press("pad"));
        assert_eq!(heard(21, button), 1);

        hosts[0].heard.lock().unwrap().set_enabled("pad", false);
        deliver(&listeners, &press("pad"));
        assert_eq!(heard(21, button), 1, "muted: not told");

        deliver(&listeners, &Out::Left { handle: "pad".into() });
        assert!(rows(&hosts[0]).is_empty() && listeners.lock().unwrap().pads.is_empty());
        assert_eq!(heard(21, devices), 2);
    }

    // The pads are the process's; which of them a core hears is the core's own.
    // Two engines in one process (two plugins in one host) each mute what they
    // like, and neither is told of the other's choice.
    #[test]
    fn one_cores_mute_is_its_own_and_another_core_goes_on_hearing_the_pad() {
        let (listeners, hosts) = listening(&[31, 32]);
        let (button, devices) = (clockwork_sys!("gamepad/in/button"), clockwork_sys!("gamepad/devices"));
        deliver(&listeners, &Out::Arrived { handle: "pad".into() });
        assert_eq!((heard(31, devices), heard(32, devices)), (1, 1));

        // core 31 mutes the pad, as its client's `/clockwork/gamepad/enable pad 0` does
        let one = ClockworkGamepad { host: hosts[0].clone() };
        one.handle(OutCommand::Enable { pad: "pad".into(), enabled: false });
        assert_eq!((heard(31, devices), heard(32, devices)), (2, 1), "only the core that muted it is told its pads again");
        assert_eq!((rows(&hosts[0]), rows(&hosts[1])), (vec![("pad".to_string(), false)], vec![("pad".to_string(), true)]));

        deliver(&listeners, &press("pad"));
        assert_eq!((heard(31, button), heard(32, button)), (0, 1), "the other core goes on hearing it");

        // muting it again changes nothing, and says nothing
        one.handle(OutCommand::Enable { pad: "pad".into(), enabled: false });
        assert_eq!(heard(31, devices), 2);
        // a refresh tells the core that asked, and no other
        one.handle(OutCommand::Refresh);
        assert_eq!((heard(31, devices), heard(32, devices)), (3, 1));
    }

    // A core that registers once pads are there starts from those pads, each
    // heard, whatever the cores before it have muted.
    #[test]
    fn a_core_that_registers_later_starts_from_the_pads_there_are() {
        let (listeners, hosts) = listening(&[41]);
        deliver(&listeners, &Out::Arrived { handle: "one".into() });
        deliver(&listeners, &Out::Arrived { handle: "two".into() });
        hosts[0].heard.lock().unwrap().set_enabled("one", false);

        let later = {
            let mut listeners = listeners.lock().unwrap();
            let host = Arc::new(Host::new(ptr::without_provenance_mut(42), heard_by, event_heard_by, &listeners.pads));
            listeners.hosts.push(host.clone());
            host
        };
        assert_eq!(rows(&later), [("one".to_string(), true), ("two".to_string(), true)]);
        let button = clockwork_sys!("gamepad/in/button");
        deliver(&listeners, &press("one"));
        assert_eq!((heard(41, button), heard(42, button)), (0, 1));
    }

    // A button and an axis are written into the room the host reserves, as
    // the messages `write_button` and `write_axis` make, and delivering them
    // allocates nothing: counted, by an allocator shown to count.
    #[global_allocator]
    static COUNTING: clockwork_corpus::counting::Counting = clockwork_corpus::counting::Counting;

    #[test]
    fn an_event_is_written_into_the_hosts_room_without_allocating() {
        use clockwork_corpus::counting::allocations_in;
        use std::sync::atomic::{AtomicUsize, Ordering};
        static WROTE: AtomicUsize = AtomicUsize::new(0);
        static ROOM: AtomicUsize = AtomicUsize::new(0);
        static RING: Mutex<[u8; 256]> = Mutex::new([0; 256]);
        extern "C" fn into_the_ring(_: *mut c_void, room: u32, fill: FillFn, fill_ctx: *mut c_void) {
            let mut ring = RING.lock().unwrap();
            assert!(room as usize <= ring.len());
            ROOM.store(room as usize, Ordering::Relaxed);
            WROTE.store(fill(fill_ctx, ring.as_mut_ptr(), room) as usize, Ordering::Relaxed);
        }
        let listeners = Mutex::new(Listeners { hosts: vec![Arc::new(Host::new(ptr::null_mut(), heard_by, into_the_ring, &[]))], pads: Vec::new() });
        let when = 0xE000_0000_8000_0000u64;
        let press = Out::from_pad_event("pad", crate::PadEvent::Button { idx: 0, pressed: true, value: 1.0, edge: crate::Edge::Press }, when);
        let stick = Out::from_pad_event("pad", crate::PadEvent::Axis { idx: 0, value: -0.5 }, when);
        // The pad has arrived, and the locks are made on their first lock on macOS: before the count.
        deliver(&listeners, &Out::Arrived { handle: "pad".into() });
        drop((listeners.lock().unwrap(), RING.lock().unwrap()));
        assert!(clockwork_corpus::counting::counts(), "the allocator counts");

        for out in [&press, &stick] {
            assert_eq!(allocations_in(|| deliver(&listeners, out)), 0);
            let mut made = [0u8; 256];
            let made = out.write(&mut made).unwrap().unwrap();
            assert_eq!(&RING.lock().unwrap()[..WROTE.load(Ordering::Relaxed)], made);
            assert_eq!(ROOM.load(Ordering::Relaxed), made.len(), "an event with its moment on it takes exactly its room");
        }
    }
}
