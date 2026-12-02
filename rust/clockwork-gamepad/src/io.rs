// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron
//! What every host shares of the way out: the event stream the pads make
//! ([`Out`], from `pads.rs`) and the registry of which pads are told to a
//! listener. The native backends, gilrs (`device.rs`: evdev / XInput) and
//! Apple's GameController framework (`gc.rs`: macOS), read hardware behind one
//! `GamepadIo` interface consumed by `ffi.rs`.

use crate::schema::{axis_room, button_room, encode_devices, encode_devices_reply, write_axis, write_button, OutCommand};
use clockwork_osc::wire::Unwritable;
use crate::state::{axis_name, button_name, wire_name, Edge, PadEvent};

// Stable handle assignment is shared protocol logic — the same rule names
// MIDI ports and web-side pads. See clockwork_osc::normalize.
pub use crate::normalize::assign_handle;

/// The (handle, enabled) registry shared with the FFI shell, which reads it to
/// answer `/clockwork/gamepad/devices/list` synchronously on the caller's thread and
/// writes it for `/clockwork/gamepad/enable`. Rows are in connect order: a row is
/// added for each [`Out::Arrived`] and dropped for each [`Out::Left`], by whoever
/// sends the stream on (`ffi.rs`), so no backend keeps rows of its own.
#[derive(Debug)]
pub struct Registry {
    rows: Vec<(String, bool)>,
    /// Applied to pads that connect later (set by `/clockwork/gamepad/enable * …`).
    default_enabled: bool,
}

impl Default for Registry {
    fn default() -> Self {
        Registry { rows: Vec::new(), default_enabled: true }
    }
}

impl Registry {
    /// Add the row for a newly-connected pad, enabled per the current default.
    pub fn connect(&mut self, handle: &str) {
        let enabled = self.default_enabled;
        self.rows.push((handle.to_string(), enabled));
    }

    /// Drop the row for a disconnected pad.
    pub fn disconnect(&mut self, handle: &str) {
        self.rows.retain(|r| r.0 != handle);
    }

    /// Toggle a pad (or `"*"` = all + the default for future pads). Returns
    /// true if anything actually changed, so no-op toggles don't broadcast.
    pub fn set_enabled(&mut self, pad: &str, enabled: bool) -> bool {
        let mut changed = false;
        if pad == "*" {
            changed |= self.default_enabled != enabled;
            self.default_enabled = enabled;
            for row in &mut self.rows {
                changed |= row.1 != enabled;
                row.1 = enabled;
            }
        } else if let Some(row) = self.rows.iter_mut().find(|r| r.0 == pad) {
            changed = row.1 != enabled;
            row.1 = enabled;
        }
        changed
    }

    pub fn enabled(&self, handle: &str) -> bool {
        self.rows.iter().any(|r| r.0 == handle && r.1)
    }

    pub fn snapshot(&self) -> Vec<(String, bool)> {
        self.rows.clone()
    }

    /// What a listener is to be told of one thing the pads said, with the
    /// rows kept as it is said: a pad arriving gets its row and one leaving
    /// loses it, and either way the devices are told; a button or an axis is
    /// told as its event unless its pad is muted. The one place the rows and
    /// the mute are applied, on every host.
    pub fn told(&mut self, out: &Out) -> Told {
        match out {
            Out::Arrived { handle } => {
                self.connect(handle);
                Told::Devices
            }
            Out::Left { handle } => {
                self.disconnect(handle);
                Told::Devices
            }
            Out::Button { handle, .. } | Out::Axis { handle, .. } if self.enabled(handle) => Told::Event,
            // muted: the pads keep its state, so unmuting replays nothing
            Out::Button { .. } | Out::Axis { .. } => Told::Nothing,
        }
    }
}

impl Registry {
    /// What a verb a listener sent comes to, with the rows kept as it asks.
    /// The one place that says what each verb does, on every host: a native
    /// core's registration (`ffi.rs`) and a page's pads (`web.rs`) both ask
    /// here and send on what comes back.
    pub fn answer(&mut self, cmd: OutCommand) -> Answer {
        match cmd {
            // Told only when it changed something, so a mute repeated says nothing.
            OutCommand::Enable { pad, enabled } => {
                if self.set_enabled(&pad, enabled) {
                    self.devices()
                } else {
                    Answer::Nothing
                }
            }
            // A refresh is a request for the list: told whether or not anything changed.
            OutCommand::Refresh => self.devices(),
            // Asking to be told is asking what there is now, every time it is
            // asked: a listener that asks again is answered again. Who is in
            // the audience is the boundary's to keep, not this crate's.
            OutCommand::DevicesList | OutCommand::Subscribe => encode_devices_reply(&self.rows).map_or(Answer::Nothing, Answer::Reply),
            OutCommand::Unsubscribe => Answer::Nothing,
            cmd @ (OutCommand::Rumble { .. } | OutCommand::RumbleStop { .. }) => Answer::ForPads(cmd),
        }
    }

    // a handle has no NUL in it (clockwork_osc::normalize), so it is always written
    fn devices(&self) -> Answer {
        encode_devices(&self.rows).map_or(Answer::Nothing, Answer::Devices)
    }
}

/// What a verb a listener sent comes to ([`Registry::answer`]).
#[derive(Debug, PartialEq)]
pub enum Answer {
    /// `/clockwork/gamepad/devices.reply`: for whoever asked.
    Reply(Vec<u8>),
    /// `/clockwork/gamepad/devices`: for everyone the listener tells, its
    /// pads as they are now.
    Devices(Vec<u8>),
    /// For the pads themselves (a rumble, its stop), which only the host's
    /// device layer can do.
    ForPads(OutCommand),
    Nothing,
}

/// What a listener is told of one [`Out`] ([`Registry::told`]).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Told {
    /// The button or axis event itself ([`Out::write`]).
    Event,
    /// The pads there are now ([`Registry::snapshot`]).
    Devices,
    Nothing,
}

/// Which names a pad's elements go by.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Names {
    /// The canonical names: a pad whose elements a backend has mapped onto
    /// the tables, as every native backend does.
    Canonical,
    /// A browser's pad in the W3C "standard" mapping: its buttons by the
    /// canonical names, and its four stick axes. An axis beyond them is a
    /// vendor's own and is numbered, never `dpad_x` / `dpad_y`, which only a
    /// native pad with a hat axis has.
    Standard,
    /// A browser's pad in no known mapping: every element numbered
    /// (`button_<i>`, `axis_<i>`).
    Numbered,
}

/// The W3C "standard" mapping defines exactly four axes (two sticks).
const STANDARD_AXES: usize = 4;

/// One thing the pads said ([`crate::pads::Pads`]): a state change, or a pad
/// arriving or leaving. Names are the canonical [`crate::state`] vocabulary.
#[derive(Debug, PartialEq)]
pub enum Out {
    /// `when`: the moment the OS saw it, as an OSC timetag.
    Button { handle: String, name: String, pressed: bool, value: f32, edge: Edge, when: u64 },
    Axis { handle: String, name: String, value: f32, when: u64 },
    /// A pad has arrived, under the handle it is known by from now.
    Arrived { handle: String },
    /// A pad has left. What it held was let go in the events before this one.
    Left { handle: String },
}

impl Out {
    /// A native pad's event, under the canonical names.
    pub fn from_pad_event(handle: &str, ev: PadEvent, when: u64) -> Out {
        Out::named(handle, ev, when, Names::Canonical)
    }

    /// Every host makes its events here, so the `/clockwork/gamepad/in/*`
    /// vocabulary cannot diverge: the element's name is the one `names` gives.
    pub fn named(handle: &str, ev: PadEvent, when: u64, names: Names) -> Out {
        match ev {
            PadEvent::Button { idx, pressed, value, edge } => Out::Button {
                handle: handle.to_string(),
                name: wire_name(button_name(idx).filter(|_| names != Names::Numbered), "button", idx),
                pressed,
                value,
                edge,
                when,
            },
            PadEvent::Axis { idx, value } => Out::Axis {
                handle: handle.to_string(),
                name: wire_name(
                    axis_name(idx).filter(|_| match names {
                        Names::Canonical => true,
                        Names::Standard => idx < STANDARD_AXES,
                        Names::Numbered => false,
                    }),
                    "axis",
                    idx,
                ),
                value,
                when,
            },
        }
    }

    /// The room a button or axis event's `/clockwork/gamepad/in/*` packet
    /// takes at most: what to reserve before [`Out::write`]. None for a pad
    /// arriving or leaving, which is told as the registry's rows.
    pub fn room(&self) -> Option<usize> {
        match self {
            Out::Button { handle, name, .. } => Some(button_room(handle, name)),
            Out::Axis { handle, name, .. } => Some(axis_room(handle, name)),
            Out::Arrived { .. } | Out::Left { .. } => None,
        }
    }

    /// A button or axis event's packet, written into `buf`, carrying its
    /// moment as the trailing timetag, as the web's does. None for a pad
    /// arriving or leaving.
    pub fn write<'b>(&self, buf: &'b mut [u8]) -> Option<Result<&'b [u8], Unwritable>> {
        match self {
            Out::Button { handle, name, pressed, value, edge, when } => Some(write_button(buf, handle, name, *pressed, *value, *edge, *when)),
            Out::Axis { handle, name, value, when } => Some(write_axis(buf, handle, name, *value, *when)),
            Out::Arrived { .. } | Out::Left { .. } => None,
        }
    }

    /// The pad a button or axis event is from.
    pub fn handle(&self) -> &str {
        match self {
            Out::Button { handle, .. } | Out::Axis { handle, .. } | Out::Arrived { handle } | Out::Left { handle } => handle,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn what_each_verb_comes_to_is_said_once_for_every_host() {
        use crate::schema::{encode_devices, encode_devices_reply, OutCommand};
        let mut r = Registry::default();
        r.connect("a");
        r.connect("b");
        let rows = |a: bool, b: bool| vec![("a".to_string(), a), ("b".to_string(), b)];

        // asked what there is: the answer is for whoever asked
        assert_eq!(r.answer(OutCommand::DevicesList), Answer::Reply(encode_devices_reply(&rows(true, true)).unwrap()));
        // asking to be told is asking what there is now, every time it is asked
        assert_eq!(r.answer(OutCommand::Subscribe), Answer::Reply(encode_devices_reply(&rows(true, true)).unwrap()));
        assert_eq!(r.answer(OutCommand::Subscribe), Answer::Reply(encode_devices_reply(&rows(true, true)).unwrap()));
        assert_eq!(r.answer(OutCommand::Unsubscribe), Answer::Nothing);

        // a mute that changes something is told to everyone the listener tells; one that changes nothing is not
        let mute = || OutCommand::Enable { pad: "a".into(), enabled: false };
        assert_eq!(r.answer(mute()), Answer::Devices(encode_devices(&rows(false, true)).unwrap()));
        assert_eq!(r.answer(mute()), Answer::Nothing);
        assert_eq!(r.answer(OutCommand::Enable { pad: "ghost".into(), enabled: false }), Answer::Nothing);

        // a refresh tells the pads whether or not anything changed
        assert_eq!(r.answer(OutCommand::Refresh), Answer::Devices(encode_devices(&rows(false, true)).unwrap()));

        // a rumble is for the pads themselves: handed on as it came, and the rows are as they were
        let rumble = OutCommand::Rumble { pad: "*".into(), strong: 1.0, weak: 0.5, duration_ms: 100 };
        assert_eq!(r.answer(rumble.clone()), Answer::ForPads(rumble));
        let stop = OutCommand::RumbleStop { pad: "a".into() };
        assert_eq!(r.answer(stop.clone()), Answer::ForPads(stop));
        assert_eq!(r.snapshot(), rows(false, true));
    }

    #[test]
    fn registry_enable_semantics() {
        let mut r = Registry::default();
        r.connect("a");
        r.connect("b");

        assert!(r.set_enabled("a", false));
        assert!(!r.set_enabled("a", false)); // no-op → no broadcast
        assert!(!r.enabled("a"));
        assert!(r.enabled("b"));
        assert!(!r.enabled("ghost"));

        // "*" toggles everything and the default for future pads.
        assert!(r.set_enabled("*", false));
        assert!(!r.enabled("b"));
        r.connect("c");
        assert!(!r.enabled("c")); // inherits the disabled default
        assert!(r.set_enabled("*", true));
        assert!(r.enabled("a") && r.enabled("b") && r.enabled("c"));

        r.disconnect("b");
        assert_eq!(
            r.snapshot(),
            vec![("a".to_string(), true), ("c".to_string(), true)]
        );
    }

    #[test]
    fn the_registry_says_what_a_listener_is_told_of_each_thing_the_pads_said() {
        let mut r = Registry::default();
        let press = Out::from_pad_event("pad", PadEvent::Button { idx: 0, pressed: true, value: 1.0, edge: Edge::Press }, 0);
        // a pad no one has said has arrived: nothing
        assert_eq!(r.told(&press), Told::Nothing);
        // arriving gives it its row, and the devices are told
        assert_eq!(r.told(&Out::Arrived { handle: "pad".into() }), Told::Devices);
        assert_eq!(r.snapshot(), [("pad".to_string(), true)]);
        assert_eq!(r.told(&press), Told::Event);
        // muted: its events are told to no one
        r.set_enabled("pad", false);
        assert_eq!(r.told(&press), Told::Nothing);
        // leaving takes its row, and the devices are told
        assert_eq!(r.told(&Out::Left { handle: "pad".into() }), Told::Devices);
        assert!(r.snapshot().is_empty());
    }

    #[test]
    fn a_pads_elements_go_by_the_names_its_mapping_gives() {
        let button = |names, idx| match Out::named("p", PadEvent::Button { idx, pressed: true, value: 1.0, edge: Edge::Press }, 0, names) {
            Out::Button { name, .. } => name,
            other => panic!("unexpected {other:?}"),
        };
        let axis = |names, idx| match Out::named("p", PadEvent::Axis { idx, value: 0.5 }, 0, names) {
            Out::Axis { name, .. } => name,
            other => panic!("unexpected {other:?}"),
        };
        // a native pad: the tables, and numbered beyond them
        assert_eq!((button(Names::Canonical, 0), axis(Names::Canonical, 4), axis(Names::Canonical, 9)), ("south".into(), "dpad_x".into(), "axis_9".into()));
        // a browser's standard pad: the same buttons, but only the four stick axes are the standard's
        assert_eq!((button(Names::Standard, 16), axis(Names::Standard, 3), axis(Names::Standard, 4)), ("mode".into(), "right_y".into(), "axis_4".into()));
        // a browser's pad in no known mapping: everything numbered
        assert_eq!((button(Names::Numbered, 0), axis(Names::Numbered, 0)), ("button_0".into(), "axis_0".into()));
    }

    #[test]
    fn from_pad_event_names_canonical_and_generic() {
        match Out::from_pad_event("p", PadEvent::Button { idx: 0, pressed: true, value: 1.0, edge: Edge::Press }, 0) {
            Out::Button { name, .. } => assert_eq!(name, "south"),
            other => panic!("unexpected {other:?}"),
        }
        match Out::from_pad_event("p", PadEvent::Axis { idx: 9, value: 0.5 }, 0) {
            Out::Axis { name, .. } => assert_eq!(name, "axis_9"),
            other => panic!("unexpected {other:?}"),
        }
    }

    #[test]
    fn an_event_carries_the_moment_it_was_seen() {
        // The web stamps each pad event with when it arrived; natively the
        // backend's moment rides on the event the same way, so a client reads
        // one shape on every host.
        use clockwork_osc::wire::{Arg, Message};
        let when = 0xE000_0000_4000_0000u64;
        for out in [
            Out::from_pad_event("p", PadEvent::Button { idx: 0, pressed: true, value: 1.0, edge: Edge::Press }, when),
            Out::from_pad_event("p", PadEvent::Axis { idx: 0, value: 0.5 }, when),
        ] {
            let mut buf = [0u8; 128];
            let bytes = out.write(&mut buf).unwrap().unwrap();
            let m = Message::parse(bytes).unwrap();
            assert_eq!(m.args().last(), Some(Arg::TimeTag(clockwork_osc::Timetag::from_ntp(when))), "{}", m.address());
        }
        for out in [Out::Arrived { handle: "p".into() }, Out::Left { handle: "p".into() }] {
            assert!(out.room().is_none() && out.write(&mut [0u8; 8]).is_none());
        }
    }
}
