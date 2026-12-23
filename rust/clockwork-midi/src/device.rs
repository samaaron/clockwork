// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron
//! midir-backed device IO: enumerate, open/close, send, and per-port input
//! callbacks. The same midir API serves native (CoreMIDI/ALSA/WinMM) and, later,
//! web (Web MIDI), so this module is platform-agnostic; threading and the FFI
//! shell live in the platform-specific [`crate::ffi`] layer.
//!
//! Ports are addressed by their normalized handle (see [`crate::normalize`]).
//! Devices are opened explicitly via `enable_*`.

use std::collections::HashSet;
use std::sync::Arc;
use std::thread::JoinHandle;

use clockwork_log::CoreRef;
use midir::{MidiInput, MidiOutput};

use crate::normalize::{normalize_ports, PortInfo};

// MIDI port storage is backed differently per platform. On Linux a single ALSA
// sequencer client hosts every input port and a second hosts every output port
// (see `linux_ports` / midir's `shared` module): opening one client per port
// exhausts ALSA's per-system client/queue limits. Elsewhere
// (CoreMIDI/WinMM) there is no such cap, so we keep midir's one-connection-per-
// port model unchanged.
#[cfg(target_os = "linux")]
use linux_ports::{Inputs, Outputs};

/// Whether ALSA's sequencer is there to ask. midir reaches MIDI on Linux
/// through the sequencer, whose device is `/dev/snd/seq`; a machine without
/// the `snd-seq` module (a CI runner, a container, a headless box) has no such
/// file, and every client ALSA is asked to open on it fails — after libasound
/// has printed "open /dev/snd/seq failed: No such file or directory" to
/// stderr itself, which no flag of ours quiets. Asked first, there is nothing
/// to print: no sequencer means no ports, said once (see `MidiIo::new`).
#[cfg(target_os = "linux")]
pub(crate) fn sequencer_present() -> bool {
    sequencer_at(std::path::Path::new("/dev/snd/seq"))
}

#[cfg(target_os = "linux")]
fn sequencer_at(dev: &std::path::Path) -> bool {
    dev.exists()
}

#[cfg(not(target_os = "linux"))]
pub(crate) fn sequencer_present() -> bool {
    true
}
#[cfg(not(target_os = "linux"))]
use per_port::{Inputs, Outputs};

/// Invoked for each inbound message on midir's input thread:
/// `(normalized_port, raw_os_name, timestamp_us, when, raw_bytes)`. The raw OS
/// name rides along so the engine can label a clock timeline with the
/// friendly name. `timestamp_us` is the OS's stamp, in microseconds from an
/// origin the OS picks; `when` is that stamp on the engine's clock, as an OSC
/// timetag ([`crate::stamp`]).
pub type InputCallback = Arc<dyn Fn(&str, &str, u64, u64, &[u8]) + Send + Sync + 'static>;

/// Owns all open MIDI connections plus the last-enumerated port lists.
pub struct MidiIo {
    client_name: String,
    inputs: Inputs,
    outputs: Outputs,
    in_ports: Vec<PortInfo>,
    out_ports: Vec<PortInfo>,
    // "Open everything" intent (set by enable_all). When set, refresh() re-opens
    // any newly-appeared ports so a re-plugged device resumes I/O on its own.
    want_all_in: bool,
    want_all_out: bool,
    // Offer Windows' built-in software synth as an output. Off by default:
    // see `is_software_synth`.
    want_software_synths: bool,
    // The callback the OS calls, kept so a test can be a port.
    #[cfg(test)]
    heard: InputCallback,
}

/// A port list as `(normalized_name, is_open)` pairs.
pub type PortList = Vec<(String, bool)>;

impl MidiIo {
    /// `core`: the one that starts the process's MIDI, told what it finds.
    pub fn new(core: *mut clockwork_log::ClockworkCore, client_name: impl Into<String>, on_input: InputCallback) -> Self {
        let client_name = client_name.into();
        if !sequencer_present() {
            clockwork_log::log!(core, "[midi] no ALSA sequencer (/dev/snd/seq): no MIDI ports on this machine");
        }
        #[cfg(test)]
        let heard = on_input.clone();
        let mut io = Self {
            inputs: Inputs::new(CoreRef::new(core), &client_name, on_input),
            outputs: Outputs::new(CoreRef::new(core), &client_name),
            client_name,
            in_ports: Vec::new(),
            out_ports: Vec::new(),
            want_all_in: false,
            want_all_out: false,
            want_software_synths: false,
            #[cfg(test)]
            heard,
        };
        io.refresh();
        io
    }

    /// `tell` is called when a port opens after the call that enabled it has
    /// returned, on a thread of its own and with nothing of this locked.
    pub fn on_late(&mut self, tell: Arc<dyn Fn() + Send + Sync>) {
        self.inputs.on_late(tell.clone());
        self.outputs.on_late(tell);
    }

    /// Give up the ports still opening, and open no more. The threads are for
    /// the caller to join once it has let go of the lock this is behind.
    pub fn finish(&mut self) -> Vec<JoinHandle<()>> {
        let mut threads = self.inputs.finish();
        threads.extend(self.outputs.finish());
        threads
    }

    /// A message as if a port had sent it, through the callback the OS calls.
    #[cfg(test)]
    pub(crate) fn hear(&self, norm: &str, raw: &str, ts_us: u64, when: u64, bytes: &[u8]) {
        (self.heard)(norm, raw, ts_us, when, bytes)
    }

    /// Offer, or hide, the software synths the OS advertises — see
    /// `is_software_synth`. Hidden by default. Re-enumerates on a real change
    /// so the next port list reflects it without waiting for a hotplug.
    pub fn set_software_synths(&mut self, want: bool) {
        if self.want_software_synths == want {
            return;
        }
        self.want_software_synths = want;
        self.refresh();
    }

    /// Whether software synths are currently offered.
    pub fn software_synths(&self) -> bool {
        self.want_software_synths
    }

    /// Re-enumerate available ports (call on hotplug / refresh). Connections to
    /// vanished ports are dropped (closing the dead handle so a re-plug of the
    /// same name reconnects instead of being treated as already-open), and if an
    /// "open all" intent is set, newly-appeared ports are reopened.
    pub fn refresh(&mut self) {
        // No sequencer, no ports: asked anyway, ALSA says so on stderr for
        // every client, every boot (sequencer_present).
        let ask = sequencer_present();
        // Skip our own ports so "open everything" can't subscribe our inputs to
        // our own outputs (self-wired feedback loops + duplicate ports, #3543).
        if !ask {
            self.in_ports.clear();
            self.out_ports.clear();
        } else if let Ok(mi) = MidiInput::new(&self.client_name) {
            self.in_ports = normalize_ports(&port_names_in(&mi));
            self.in_ports.retain(|p| !is_own_port(&p.raw));
        }
        if !ask {
            // nothing to enumerate
        } else if let Ok(mo) = MidiOutput::new(&self.client_name) {
            self.out_ports = normalize_ports(&port_names_out(&mo));
            self.out_ports.retain(|p| !is_own_port(&p.raw));
            if !self.want_software_synths {
                self.out_ports.retain(|p| !is_software_synth(&p.raw));
            }
        }
        {
            let live_in: HashSet<&str> =
                self.in_ports.iter().map(|p| p.normalized.as_str()).collect();
            self.inputs.retain_live(&live_in);
            let live_out: HashSet<&str> =
                self.out_ports.iter().map(|p| p.normalized.as_str()).collect();
            self.outputs.retain_live(&live_out);
        }
        if self.want_all_in {
            self.enable_all(true, true);
        }
        if self.want_all_out {
            self.enable_all(false, true);
        }
    }

    /// (inputs, outputs) as `(normalized_name, is_open)` pairs.
    pub fn port_lists(&self) -> (PortList, PortList) {
        let ins = self
            .in_ports
            .iter()
            .map(|p| (p.normalized.clone(), self.inputs.is_open(&p.normalized)))
            .collect();
        let outs = self
            .out_ports
            .iter()
            .map(|p| (p.normalized.clone(), self.outputs.is_open(&p.normalized)))
            .collect();
        (ins, outs)
    }

    /// Open (or close) an input port by normalized name. Returns true on success
    /// (or if already in the requested state). False too for a port that is
    /// taking its time: see `on_late`.
    pub fn enable_input(&mut self, norm: &str, enable: bool) -> bool {
        if !enable {
            self.inputs.disable(norm);
            return true;
        }
        self.inputs.enable(&self.client_name, &[norm.to_string()]);
        self.inputs.is_open(norm)
    }

    /// Open (or close) an output port by normalized name.
    pub fn enable_output(&mut self, norm: &str, enable: bool) -> bool {
        if !enable {
            self.outputs.disable(norm);
            return true;
        }
        self.outputs.enable(&self.client_name, &[norm.to_string()]);
        self.outputs.is_open(norm)
    }

    /// Enable (or disable) every available input/output port, and remember the
    /// intent so refresh() can reopen ports that appear later (e.g. on re-plug).
    pub fn enable_all(&mut self, input: bool, enable: bool) {
        if input {
            self.want_all_in = enable;
        } else {
            self.want_all_out = enable;
        }
        let names: Vec<String> = if input {
            self.in_ports.iter().map(|p| p.normalized.clone()).collect()
        } else {
            self.out_ports.iter().map(|p| p.normalized.clone()).collect()
        };
        match (input, enable) {
            (true, true) => self.inputs.enable(&self.client_name, &names),
            (false, true) => self.outputs.enable(&self.client_name, &names),
            (true, false) => names.iter().for_each(|n| self.inputs.disable(n)),
            (false, false) => names.iter().for_each(|n| self.outputs.disable(n)),
        }
    }

    /// Send raw bytes to an open output (`"*"` = all open outputs).
    pub fn send(&mut self, port: &str, bytes: &[u8]) {
        self.outputs.send(port, bytes);
    }

    /// Send raw bytes to an open output `delay` from now, letting the PLATFORM
    /// hold the message — the kernel on Linux, the MIDI server on macOS.
    ///
    /// This is what a MIDI clock wants. Sending on time from a thread of ours
    /// means waking that thread on time, and the jitter in that wakeup lands
    /// directly on the wire. False if the message could not be queued; check
    /// [`Self::schedules`] first.
    pub fn send_at(&mut self, port: &str, bytes: &[u8], delay: std::time::Duration) -> bool {
        self.outputs.send_at(port, bytes, delay)
    }

    /// Whether this platform's outputs can hold a message until it is due.
    /// False on WinMM, which has no timestamped short-message send at all.
    pub fn schedules(&self) -> bool {
        self.outputs.schedules()
    }

    /// Names of currently open output ports (used to fan out generated clock).
    pub fn open_outputs(&self) -> Vec<String> {
        self.outputs.open_keys()
    }
}

// ── The process's MIDI IO, shared with whoever else must not open a client ──
//
// Opening MIDI output is not a private act. On Linux every output port lives
// on ONE shared ALSA sequencer client (see `linux_ports`) —
// a second subsystem that opened its own would spend a client and a queue per
// port and eventually exhaust both, which is the exact bug that module exists
// to prevent. Elsewhere it would merely mean the same device appearing twice
// in the OS registry under our own name.
//
// So there is one `MidiIo` per process, the process's MIDI that every core's
// handle shares (ffi.rs, `ProcessMidi`), and this is how another subsystem
// finds it. `clockwork-sinks` uses it: an event sink
// onto a MIDI port sends through the same connections `/clockwork/midi/out/*`
// does, and enabling the port means the same thing to both.
//
// A `Weak`, deliberately. The subsystem's lifetime is the cores' — it goes
// with the last core's `clockwork_midi_destroy` — and a strong reference here
// would keep midir connections open past it. A holder that finds `None` has its answer:
// there is no MIDI subsystem in this build or at this moment, and a sink onto
// a MIDI port must refuse rather than pretend.
static SHARED: std::sync::Mutex<Option<std::sync::Weak<std::sync::Mutex<MidiIo>>>> =
    std::sync::Mutex::new(None);

/// Publish this process's MIDI IO. Called when the process's MIDI starts.
pub fn publish_shared(io: &Arc<std::sync::Mutex<MidiIo>>) {
    if let Ok(mut g) = SHARED.lock() {
        *g = Some(Arc::downgrade(io));
    }
}

/// This process's MIDI IO, or `None` if no subsystem is alive.
pub fn shared() -> Option<Arc<std::sync::Mutex<MidiIo>>> {
    SHARED.lock().ok().and_then(|g| g.as_ref().and_then(|w| w.upgrade()))
}

fn port_names_in(mi: &MidiInput) -> Vec<String> {
    mi.ports()
        .iter()
        .map(|p| mi.port_name(p).unwrap_or_default())
        .collect()
}

fn port_names_out(mo: &MidiOutput) -> Vec<String> {
    mo.ports()
        .iter()
        .map(|p| mo.port_name(p).unwrap_or_default())
        .collect()
}

/// The names we give our own MIDI ports on every backend (the add_port / connect
/// sites below). The enumeration filter skips ports bearing these names so "open
/// everything" can't wire us to ourselves — keyed on the name we
/// assign, not the client name, so it works across ALSA/CoreMIDI/WinMM and also
/// skips a second clockwork instance's internal ports.
const OWN_IN_PORT: &str = "clockwork-midi-in";
const OWN_OUT_PORT: &str = "clockwork-midi-out";
use crate::watcher::HOTSWAP_CLIENT_NAME;

/// True when an enumerated raw port name is one of our own ports.
fn is_own_port(raw: &str) -> bool {
    raw.contains(OWN_IN_PORT) || raw.contains(OWN_OUT_PORT)
        // The hot-swap watcher's ALSA announce port is a distinct client, so
        // the I/O port names above don't cover it (its NO_EXPORT capability
        // doesn't help either — midir's filter only checks for WRITE|SUBS).
        || raw.contains(HOTSWAP_CLIENT_NAME)
}

/// True when a raw port name is a software synth the OS advertises rather than
/// a device anyone patched in.
///
/// That means one thing: Microsoft's GS Wavetable Synth, which every
/// Windows install carries. It is not hardware, it is not low latency (tens of
/// milliseconds before a note sounds, which is the whole budget of a timing
/// engine), and no pro audio host offers it as a real output. It being always
/// present is the problem: it takes the first slot in every enumeration, so
/// anything that picks "the first output port" picks a synth the user did not
/// ask for and cannot rely on.
///
/// A CI runner shows the sharp edge of the same thing — the port is LISTED and
/// then refuses to open, because the service context has no access to it.
///
/// Hidden by default, restored by `set_software_synths(true)` for anyone who
/// does want it: on a bare Windows laptop with no interface, it is the only way
/// to hear MIDI at all.
fn is_software_synth(raw: &str) -> bool {
    // Match on the distinctive middle rather than the whole string: the name
    // carries an index prefix on some paths ("0: Microsoft GS Wavetable Synth")
    // and has been spelled with and without "Microsoft " across Windows
    // versions.
    let lower = raw.to_ascii_lowercase();
    lower.contains("gs wavetable")
}

/// Linux/ALSA storage: all inputs share one sequencer client, all outputs share
/// another (midir's `shared` module). This keeps the count of ALSA seq clients
/// and queues constant no matter how many ports are open. Each `enable` still
/// enumerates with a throwaway client to
/// resolve the device address for a normalized handle, then subscribes the port
/// onto the persistent shared client.
#[cfg(target_os = "linux")]
mod linux_ports {
    use std::collections::HashSet;
    use std::sync::Arc;
    use std::thread::JoinHandle;

    use clockwork_log::CoreRef;

    use midir::shared::{SharedInput, SharedInputCallback, SharedOutput};
    use midir::Ignore;

    use super::{normalize_ports, port_names_in, port_names_out, InputCallback, OWN_IN_PORT, OWN_OUT_PORT};
    use midir::{MidiInput, MidiOutput};

    pub struct Inputs {
        // None if the shared ALSA client could not be opened; all enables then
        // no-op to false, mirroring the per-port path's graceful degradation.
        shared: Option<SharedInput>,
        open: HashSet<String>,
    }

    impl Inputs {
        pub fn new(_core: CoreRef, client_name: &str, on_input: InputCallback) -> Self {
            // One queue stamps every port, so one clock maps them all.
            let clock = std::sync::Mutex::new(crate::stamp::StampClock::new());
            let stamped: SharedInputCallback = std::sync::Arc::new(move |norm: &str, raw: &str, ts: u64, bytes: &[u8]| {
                let when = clock.lock().unwrap().timetag(ts, crate::stamp::now_unix_us());
                on_input(norm, raw, ts, when, bytes)
            });
            let shared = if super::sequencer_present() { SharedInput::new(client_name, Ignore::None, stamped).ok() } else { None };
            Inputs {
                shared,
                open: HashSet::new(),
            }
        }

        pub fn is_open(&self, norm: &str) -> bool {
            self.open.contains(norm)
        }

        pub fn disable(&mut self, norm: &str) {
            if let Some(shared) = &self.shared {
                shared.remove_port(norm);
            }
            self.open.remove(norm);
        }

        pub fn retain_live(&mut self, live: &HashSet<&str>) {
            let gone: Vec<String> = self
                .open
                .iter()
                .filter(|n| !live.contains(n.as_str()))
                .cloned()
                .collect();
            for n in gone {
                self.disable(&n);
            }
        }

        /// Nothing here opens late: the sequencer waits for no device.
        pub fn on_late(&mut self, _tell: Arc<dyn Fn() + Send + Sync>) {}

        pub fn finish(&mut self) -> Vec<JoinHandle<()>> {
            Vec::new()
        }

        pub fn enable(&mut self, client_name: &str, norms: &[String]) {
            for norm in norms {
                self.open(client_name, norm);
            }
        }

        fn open(&mut self, client_name: &str, norm: &str) -> bool {
            if self.open.contains(norm) {
                return true;
            }
            let shared = match &self.shared {
                Some(s) => s,
                None => return false,
            };
            // No sequencer, no port — and no ALSA line on stderr for asking.
            if !super::sequencer_present() {
                return false;
            }
            let midi_in = match MidiInput::new(client_name) {
                Ok(m) => m,
                Err(_) => return false,
            };
            let ports = midi_in.ports();
            let infos = normalize_ports(&port_names_in(&midi_in));
            let idx = match infos.iter().position(|pi| pi.normalized == norm) {
                Some(i) => i,
                None => return false,
            };
            if shared.add_port(&ports[idx].id(), OWN_IN_PORT, norm, &infos[idx].raw) {
                self.open.insert(norm.to_string());
                true
            } else {
                false
            }
        }
    }

    pub struct Outputs {
        shared: Option<SharedOutput>,
    }

    impl Outputs {
        pub fn new(_core: CoreRef, client_name: &str) -> Self {
            Outputs {
                shared: if super::sequencer_present() { SharedOutput::new(client_name).ok() } else { None },
            }
        }

        pub fn is_open(&self, norm: &str) -> bool {
            self.shared.as_ref().is_some_and(|s| s.contains(norm))
        }

        pub fn disable(&mut self, norm: &str) {
            if let Some(shared) = &mut self.shared {
                shared.remove_port(norm);
            }
        }

        pub fn retain_live(&mut self, live: &HashSet<&str>) {
            let shared = match &mut self.shared {
                Some(s) => s,
                None => return,
            };
            for n in shared.labels() {
                if !live.contains(n.as_str()) {
                    shared.remove_port(&n);
                }
            }
        }

        /// Nothing here opens late: the sequencer waits for no device.
        pub fn on_late(&mut self, _tell: Arc<dyn Fn() + Send + Sync>) {}

        pub fn finish(&mut self) -> Vec<JoinHandle<()>> {
            Vec::new()
        }

        pub fn enable(&mut self, client_name: &str, norms: &[String]) {
            for norm in norms {
                self.open(client_name, norm);
            }
        }

        fn open(&mut self, client_name: &str, norm: &str) -> bool {
            // No sequencer, no port — and no ALSA line on stderr for asking.
            if !super::sequencer_present() {
                return false;
            }
            let midi_out = match MidiOutput::new(client_name) {
                Ok(m) => m,
                Err(_) => return false,
            };
            let ports = midi_out.ports();
            let infos = normalize_ports(&port_names_out(&midi_out));
            let idx = match infos.iter().position(|pi| pi.normalized == norm) {
                Some(i) => i,
                None => return false,
            };
            let shared = match &mut self.shared {
                Some(s) => s,
                None => return false,
            };
            shared.add_port(&ports[idx].id(), OWN_OUT_PORT, norm)
        }

        pub fn send(&mut self, port: &str, bytes: &[u8]) {
            let shared = match &mut self.shared {
                Some(s) => s,
                None => return,
            };
            if port == "*" {
                for label in shared.labels() {
                    shared.send(&label, bytes);
                }
            } else {
                shared.send(port, bytes);
            }
        }

        pub fn send_at(&mut self, port: &str, bytes: &[u8], delay: std::time::Duration) -> bool {
            let shared = match &mut self.shared {
                Some(s) => s,
                None => return false,
            };
            if port == "*" {
                let mut any = false;
                for label in shared.labels() {
                    any |= shared.send_at(&label, bytes, delay);
                }
                any
            } else {
                shared.send_at(port, bytes, delay)
            }
        }

        pub fn schedules(&self) -> bool {
            self.shared.as_ref().map(|s| s.schedules()).unwrap_or(false)
        }

        pub fn open_keys(&self) -> Vec<String> {
            self.shared.as_ref().map(|s| s.labels()).unwrap_or_default()
        }
    }
}

/// Default storage (CoreMIDI/WinMM): midir's one-connection-per-port model,
/// unchanged. These platforms have no per-client kernel cap, so there is nothing
/// to share.
#[cfg(not(target_os = "linux"))]
mod per_port {
    use std::collections::HashSet;
    use std::thread::JoinHandle;

    use clockwork_log::CoreRef;
    use midir::{ConnectWait, Ignore, MidiInput, MidiInputConnection, MidiOutput, MidiOutputConnection};

    use super::{normalize_ports, port_names_in, port_names_out, InputCallback, OWN_IN_PORT, OWN_OUT_PORT};
    use crate::opening::{OnLate, Ports, DEVICE_PATIENCE};

    /// A port list's place and OS name for `norm`, if it is there.
    fn find(names: &[String], norm: &str) -> Option<(usize, String)> {
        normalize_ports(names).into_iter().enumerate().find(|(_, p)| p.normalized == norm).map(|(i, p)| (i, p.raw))
    }

    fn say_if_given_up(core: CoreRef, raw: &str, wait: &ConnectWait) {
        if wait.timed_out() {
            clockwork_log::log!(core.ptr(), "[midi] '{raw}' did not open in time (is it switched on?) - carrying on without it; it is tried again when the MIDI devices change");
        }
    }

    fn open_input(core: CoreRef, client_name: &str, norm: &str, on_input: &InputCallback, wait: &ConnectWait) -> Option<MidiInputConnection<()>> {
        let mut midi_in = MidiInput::new(client_name).ok()?;
        midi_in.ignore(Ignore::None); // we want sysex, timing and active-sensing
        midi_in.set_connect_wait(wait);
        let ports = midi_in.ports();
        let (idx, raw) = find(&port_names_in(&midi_in), norm)?;
        let cb = on_input.clone();
        let (name, heard_as) = (norm.to_string(), raw.clone());
        // A clock per connection: an OS may start its stamps afresh when a
        // port is opened again.
        let mut clock = crate::stamp::StampClock::new();
        let conn = midi_in.connect(
            ports.get(idx)?,
            OWN_IN_PORT,
            move |ts, bytes, _| {
                let when = clock.timetag(ts, crate::stamp::now_unix_us());
                cb(&name, &heard_as, ts, when, bytes)
            },
            (),
        );
        say_if_given_up(core, &raw, wait);
        conn.ok()
    }

    fn open_output(core: CoreRef, client_name: &str, norm: &str, wait: &ConnectWait) -> Option<MidiOutputConnection> {
        let mut midi_out = MidiOutput::new(client_name).ok()?;
        midi_out.set_connect_wait(wait);
        let ports = midi_out.ports();
        let (idx, raw) = find(&port_names_out(&midi_out), norm)?;
        let conn = midi_out.connect(ports.get(idx)?, OWN_OUT_PORT);
        say_if_given_up(core, &raw, wait);
        conn.ok()
    }

    pub struct Inputs {
        core: CoreRef,
        ports: Ports<MidiInputConnection<()>>,
        on_input: InputCallback,
    }

    impl Inputs {
        pub fn new(core: CoreRef, _client_name: &str, on_input: InputCallback) -> Self {
            Inputs { core, ports: Ports::new(DEVICE_PATIENCE), on_input }
        }

        pub fn on_late(&mut self, tell: OnLate) {
            self.ports.on_late(tell);
        }

        pub fn finish(&mut self) -> Vec<JoinHandle<()>> {
            self.ports.finish()
        }

        pub fn is_open(&self, norm: &str) -> bool {
            self.ports.is_open(norm)
        }

        pub fn disable(&mut self, norm: &str) {
            self.ports.close(norm);
        }

        pub fn retain_live(&mut self, live: &HashSet<&str>) {
            self.ports.retain_live(live);
        }

        pub fn enable(&mut self, client_name: &str, norms: &[String]) {
            let (core, client, on_input) = (self.core, client_name.to_string(), self.on_input.clone());
            self.ports.open_all(norms, move |norm, wait| open_input(core, &client, norm, &on_input, wait));
        }
    }

    pub struct Outputs {
        core: CoreRef,
        ports: Ports<MidiOutputConnection>,
    }

    impl Outputs {
        pub fn new(core: CoreRef, _client_name: &str) -> Self {
            Outputs { core, ports: Ports::new(DEVICE_PATIENCE) }
        }

        pub fn on_late(&mut self, tell: OnLate) {
            self.ports.on_late(tell);
        }

        pub fn finish(&mut self) -> Vec<JoinHandle<()>> {
            self.ports.finish()
        }

        pub fn is_open(&self, norm: &str) -> bool {
            self.ports.is_open(norm)
        }

        pub fn disable(&mut self, norm: &str) {
            self.ports.close(norm);
        }

        pub fn retain_live(&mut self, live: &HashSet<&str>) {
            self.ports.retain_live(live);
        }

        pub fn enable(&mut self, client_name: &str, norms: &[String]) {
            let (core, client) = (self.core, client_name.to_string());
            self.ports.open_all(norms, move |norm, wait| open_output(core, &client, norm, wait));
        }

        pub fn send(&mut self, port: &str, bytes: &[u8]) {
            self.ports.with_open(|open| {
                for (_, conn) in open.filter(|(k, _)| port == "*" || *k == port) {
                    let _ = conn.send(bytes);
                }
            });
        }

        pub fn send_at(&mut self, port: &str, bytes: &[u8], delay: std::time::Duration) -> bool {
            self.ports.with_open(|open| {
                let mut any = false;
                for (_, conn) in open.filter(|(k, _)| port == "*" || *k == port) {
                    any |= conn.send_at(bytes, delay).is_ok();
                }
                any
            })
        }

        /// Asked of the open connections rather than of the platform, because
        /// the capability is the connection's. With none open there is nothing
        /// to schedule to, so false — not an optimistic guess.
        pub fn schedules(&self) -> bool {
            self.ports.with_open(|open| {
                let mut each = open.map(|(_, c)| c.schedules()).peekable();
                each.peek().is_some() && each.all(|s| s)
            })
        }

        pub fn open_keys(&self) -> Vec<String> {
            self.ports.with_open(|open| open.map(|(k, _)| k.clone()).collect())
        }
    }
}

#[cfg(test)]
mod tests {
    #[cfg(target_os = "linux")]
    #[test]
    fn the_sequencer_is_asked_for_only_where_its_device_is() {
        use std::path::Path;
        assert!(!super::sequencer_at(Path::new("/dev/snd/there-is-no-such-sequencer")));
        assert!(super::sequencer_at(Path::new("/dev/null")));
    }

    use super::{is_own_port, is_software_synth};
    use crate::normalize::normalize_ports;

    // Regression guard: enumeration must drop clockwork's own
    // ports (else "open everything" subscribes our inputs to our own outputs,
    // creating ~N× MIDI feedback and a bank of duplicate self-wired ports).
    #[test]
    fn own_ports_excluded_external_kept() {
        let raws = vec![
            "clockwork:clockwork-midi-out 130:50".to_string(), // own -> drop
            "clockwork:clockwork-midi-in 129:3".to_string(),   // own -> drop
            "Midi Through:Midi Through Port-0 14:0".to_string(),  // ext -> keep
            "nanoKONTROL2:nanoKONTROL2 MIDI 1 24:0".to_string(),  // ext -> keep
        ];
        let kept: Vec<_> = normalize_ports(&raws)
            .into_iter()
            .filter(|p| !is_own_port(&p.raw))
            .collect();
        assert_eq!(kept.len(), 2, "kept: {:?}", kept.iter().map(|p| &p.raw).collect::<Vec<_>>());
        assert!(kept.iter().all(|p| !p.raw.contains("clockwork-midi-")));
    }

    // Keyed on the port name we assign, not the client name — so a real device on
    // a client coincidentally named "clockwork" is still kept, and our own ports
    // are caught on any backend (ALSA/CoreMIDI/WinMM name formats differ).
    #[test]
    fn matches_assigned_port_name_not_client_name() {
        assert!(is_own_port("clockwork:clockwork-midi-in 1:0"));
        assert!(is_own_port("clockwork:clockwork-midi-out 1:0"));
        assert!(is_own_port("clockwork-midi-out")); // bare CoreMIDI-style name
        assert!(!is_own_port("clockwork:Launchpad MIDI 1 1:0")); // client-name collision, real device kept
        assert!(!is_own_port("nanoKONTROL2:nanoKONTROL2 MIDI 1 1:0"));
    }

    #[test]
    fn the_windows_software_synth_is_recognised_however_it_is_spelled() {
        // The name has carried an index prefix on some paths and has been
        // written with and without "Microsoft " across Windows versions, so
        // the match is on the distinctive middle.
        assert!(is_software_synth("Microsoft GS Wavetable Synth"));
        assert!(is_software_synth("0: Microsoft GS Wavetable Synth"));
        assert!(is_software_synth("GS Wavetable Synth"));
        assert!(is_software_synth("microsoft gs wavetable synth 0"));
    }

    #[test]
    fn real_devices_are_not_mistaken_for_it() {
        // Nothing here is Microsoft's synth, including names that share a word
        // with it — a hardware wavetable synth is still hardware.
        assert!(!is_software_synth("Launchpad MIDI 1"));
        assert!(!is_software_synth("nanoKONTROL2"));
        assert!(!is_software_synth("Waldorf Blofeld"));
        assert!(!is_software_synth("Wavetable Explorer"));
        assert!(!is_software_synth("IAC Driver Bus 1"));
    }
}
