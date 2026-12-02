// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//! The pads there are: each one's handle and state, and the events they make.
//!
//! Every backend (gilrs, Apple's GameController, the browser's Gamepad API)
//! only reads hardware. It tells what it reads here, by whatever key it knows
//! a pad by, and what comes out is the one stream every host sends: a pad
//! arriving under its handle, a button or an axis that changed, and a pad
//! leaving. A pad that leaves lets go of everything it held first, so nothing
//! stays held with whoever was listening.
//!
//! Which listener hears which pad (`/clockwork/gamepad/enable`) is not decided
//! here: a muted pad's state is kept all the same, so unmuting it replays
//! nothing.

use crate::io::{Names, Out};
use crate::normalize::assign_handle;
use crate::state::{PadEvent, PadState};

/// The pads, in the order they arrived. `K` is the backend's key for a pad;
/// `D` is whatever the backend keeps with one (the elements it reads).
pub struct Pads<K, D = ()> {
    pads: Vec<Pad<K, D>>,
}

struct Pad<K, D> {
    key: K,
    handle: String,
    names: Names,
    state: PadState,
    data: D,
}

/// What a backend reads from one pad, told to the pad's state: only what
/// changed becomes an event.
pub struct Readings<'a> {
    state: &'a mut PadState,
    events: Vec<PadEvent>,
}

impl Readings<'_> {
    /// A button with its own word on whether it is pressed.
    pub fn button(&mut self, idx: usize, pressed: bool, value: f32) {
        self.events.extend(self.state.set_button(idx, pressed, value));
    }

    /// A button's value alone: pressed or not is decided from it.
    pub fn button_value(&mut self, idx: usize, value: f32) {
        self.events.extend(self.state.set_button_value(idx, value));
    }

    /// A button going down or coming up, with no value said.
    pub fn button_held(&mut self, idx: usize, pressed: bool) {
        self.events.extend(self.state.set_button_held(idx, pressed));
    }

    pub fn axis(&mut self, idx: usize, value: f32) {
        self.events.extend(self.state.set_axis(idx, value));
    }
}

impl<K, D> Pad<K, D> {
    fn read(&mut self, when: impl FnOnce() -> u64, out: &mut Vec<Out>, read: impl FnOnce(&mut D, &mut Readings<'_>)) {
        let mut readings = Readings { state: &mut self.state, events: Vec::new() };
        read(&mut self.data, &mut readings);
        if readings.events.is_empty() {
            return;
        }
        let when = when();
        out.extend(readings.events.into_iter().map(|ev| Out::named(&self.handle, ev, when, self.names)));
    }
}

impl<K, D> Default for Pads<K, D> {
    fn default() -> Self {
        Self::new()
    }
}

impl<K, D> Pads<K, D> {
    /// No pads yet. Const, so a process can hold its pads in a static.
    pub const fn new() -> Self {
        Pads { pads: Vec::new() }
    }
}

impl<K: PartialEq, D> Pads<K, D> {

    /// A pad arriving, named `raw_name` by its backend: it gets a handle no
    /// other pad here has, and [`Out::Arrived`] says so. False, and nothing
    /// said, for a pad already here. Its elements go by the canonical names.
    pub fn connect(&mut self, key: K, raw_name: &str, data: D, out: &mut Vec<Out>) -> bool {
        self.connect_as(key, raw_name, Names::Canonical, data, out)
    }

    /// [`connect`](Self::connect), for a pad whose elements go by the names
    /// `names` gives (a browser's pad, whose mapping is its own to say).
    pub fn connect_as(&mut self, key: K, raw_name: &str, names: Names, data: D, out: &mut Vec<Out>) -> bool {
        if self.contains(&key) {
            return false;
        }
        let handle = assign_handle(raw_name, |h| self.pads.iter().any(|p| p.handle == h));
        out.push(Out::Arrived { handle: handle.clone() });
        self.pads.push(Pad { key, handle, names, state: PadState::new(), data });
        true
    }

    /// A pad leaving at `when`: everything it held is let go, as events, then
    /// [`Out::Left`] says it has gone, and its handle is free again. What the
    /// backend kept with it is handed back.
    pub fn disconnect(&mut self, key: &K, when: u64, out: &mut Vec<Out>) -> Option<D> {
        let at = self.pads.iter().position(|p| p.key == *key)?;
        let mut pad = self.pads.remove(at);
        out.extend(pad.state.rest().into_iter().map(|ev| Out::named(&pad.handle, ev, when, pad.names)));
        out.push(Out::Left { handle: pad.handle });
        Some(pad.data)
    }

    /// What a backend reads from the pad `key` now: `read` is handed what the
    /// backend keeps with the pad and tells its [`Readings`]. Each change comes
    /// out as an event at `when`, which is asked for only if something changed.
    /// Nothing is read for a pad that is not here.
    pub fn read(&mut self, key: &K, when: impl FnOnce() -> u64, out: &mut Vec<Out>, read: impl FnOnce(&mut D, &mut Readings<'_>)) {
        if let Some(pad) = self.pads.iter_mut().find(|p| p.key == *key) {
            pad.read(when, out, read);
        }
    }

    /// [`read`](Self::read) for every pad in turn, in the order they arrived:
    /// for a backend that reads each pad's whole state on a tick of its own.
    pub fn read_each(&mut self, when: impl Fn() -> u64, out: &mut Vec<Out>, mut read: impl FnMut(&mut D, &mut Readings<'_>)) {
        for pad in &mut self.pads {
            pad.read(&when, out, &mut read);
        }
    }

    pub fn contains(&self, key: &K) -> bool {
        self.pads.iter().any(|p| p.key == *key)
    }

    pub fn is_empty(&self) -> bool {
        self.pads.is_empty()
    }

    /// Every pad's key, in the order they arrived.
    pub fn keys(&self) -> impl Iterator<Item = &K> {
        self.pads.iter().map(|p| &p.key)
    }

    /// The keys of the pads a client means by `pad`: the one with that handle,
    /// or every pad for `"*"`.
    pub fn named<'a>(&'a self, pad: &'a str) -> impl Iterator<Item = &'a K> {
        self.pads.iter().filter(move |p| pad == "*" || p.handle == pad).map(|p| &p.key)
    }

    /// The handle the pad `key` is known by.
    pub fn handle(&self, key: &K) -> Option<&str> {
        self.pads.iter().find(|p| p.key == *key).map(|p| p.handle.as_str())
    }

    /// What the backend keeps with the pad `key`.
    pub fn data(&self, key: &K) -> Option<&D> {
        self.pads.iter().find(|p| p.key == *key).map(|p| &p.data)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::state::Edge;
    use std::cell::Cell;

    const XBOX: &str = "Xbox Wireless Controller";

    fn handle_of(raw: &str) -> String {
        assign_handle(raw, |_| false)
    }

    #[test]
    fn a_pad_arrives_once_under_a_handle_no_other_pad_has() {
        let mut pads: Pads<u32> = Pads::new();
        let mut out = Vec::new();
        assert!(pads.connect(1, XBOX, (), &mut out));
        assert!(pads.connect(2, XBOX, (), &mut out));
        assert!(!pads.connect(1, XBOX, (), &mut out), "already here");
        let first = handle_of(XBOX);
        let second = pads.handle(&2).unwrap().to_string();
        assert_ne!(first, second, "two pads alike are told apart");
        assert_eq!(out, [Out::Arrived { handle: first.clone() }, Out::Arrived { handle: second.clone() }]);
        assert_eq!(pads.handle(&1), Some(first.as_str()));
        assert_eq!(pads.keys().copied().collect::<Vec<_>>(), [1, 2]);
        assert_eq!(pads.named("*").copied().collect::<Vec<_>>(), [1, 2]);
        assert_eq!(pads.named(&second).copied().collect::<Vec<_>>(), [2]);
        assert_eq!(pads.named("no_such_pad").count(), 0);
    }

    #[test]
    fn only_what_changed_comes_out_under_the_pads_handle_at_the_moment_given() {
        let mut pads: Pads<u32> = Pads::new();
        let mut out = Vec::new();
        pads.connect(1, XBOX, (), &mut out);
        out.clear();
        let handle = handle_of(XBOX);
        let asked = Cell::new(0);
        let when = || {
            asked.set(asked.get() + 1);
            77
        };
        pads.read(&1, when, &mut out, |_, r| {
            r.button(0, true, 1.0);
            r.button(0, true, 1.0); // the same again: nothing
            r.axis(0, 1.0);
            r.axis(1, 0.01); // inside the deadzone: nothing
        });
        assert_eq!(
            out,
            [
                Out::Button { handle: handle.clone(), name: "south".into(), pressed: true, value: 1.0, edge: Edge::Press, when: 77 },
                Out::Axis { handle: handle.clone(), name: "left_x".into(), value: 1.0, when: 77 },
            ]
        );
        assert_eq!(asked.get(), 1, "the moment is asked for once");

        // nothing changed: nothing comes out, and the moment is not asked for
        out.clear();
        pads.read(&1, when, &mut out, |_, r| r.button(0, true, 1.0));
        assert_eq!((out.len(), asked.get()), (0, 1));

        // a pad that is not here is not read
        let mut read = false;
        pads.read(&9, when, &mut out, |_, _| read = true);
        assert!(!read && out.is_empty());
    }

    #[test]
    fn each_kind_of_button_reading_makes_the_edges() {
        let mut pads: Pads<u32> = Pads::new();
        let mut out = Vec::new();
        pads.connect(1, XBOX, (), &mut out);
        out.clear();
        pads.read(&1, || 1, &mut out, |_, r| {
            r.button_held(0, true); // down, no value said: full
            r.button_value(7, 0.4); // a trigger part way: a change
            r.button_value(7, 0.9); // past the threshold: a press
            r.button_held(0, false);
        });
        let edges: Vec<(String, bool, Edge)> = out
            .iter()
            .map(|o| match o {
                Out::Button { name, pressed, edge, .. } => (name.clone(), *pressed, *edge),
                other => panic!("expected a button, got {other:?}"),
            })
            .collect();
        assert_eq!(
            edges,
            [
                ("south".to_string(), true, Edge::Press),
                ("right_trigger".to_string(), false, Edge::Change),
                ("right_trigger".to_string(), true, Edge::Press),
                ("south".to_string(), false, Edge::Release),
            ]
        );
    }

    #[test]
    fn a_pad_that_leaves_lets_go_of_what_it_held_and_then_is_gone() {
        let mut pads: Pads<u32, &str> = Pads::new();
        let mut out = Vec::new();
        pads.connect(1, XBOX, "its elements", &mut out);
        pads.read(&1, || 5, &mut out, |_, r| {
            r.button(0, true, 1.0);
            r.button(1, true, 1.0);
            r.button(1, false, 0.0); // pressed and let go: not held
            r.axis(3, -1.0);
        });
        out.clear();
        let handle = handle_of(XBOX);
        assert_eq!(pads.disconnect(&1, 99, &mut out), Some("its elements"));
        assert_eq!(
            out,
            [
                Out::Button { handle: handle.clone(), name: "south".into(), pressed: false, value: 0.0, edge: Edge::Release, when: 99 },
                Out::Axis { handle: handle.clone(), name: "right_y".into(), value: 0.0, when: 99 },
                Out::Left { handle: handle.clone() },
            ]
        );
        assert!(pads.is_empty() && !pads.contains(&1));
        assert_eq!(pads.disconnect(&1, 100, &mut out), None, "gone already");
        assert_eq!(out.len(), 3);

        // its handle is free: the next pad alike takes it, and starts with nothing held
        out.clear();
        pads.connect(4, XBOX, "another's", &mut out);
        assert_eq!(out, [Out::Arrived { handle: handle.clone() }]);
        out.clear();
        pads.read(&4, || 6, &mut out, |_, r| r.button(0, true, 1.0));
        assert!(matches!(out[..], [Out::Button { edge: Edge::Press, .. }]), "{out:?}");
    }

    #[test]
    fn a_pad_keeps_the_names_it_arrived_with_until_it_has_left() {
        let mut pads: Pads<u32, &str> = Pads::new();
        let mut out = Vec::new();
        pads.connect_as(1, "Some Flight Stick", Names::Numbered, "kept", &mut out);
        assert_eq!(pads.data(&1), Some(&"kept"));
        out.clear();
        pads.read(&1, || 1, &mut out, |_, r| {
            r.button(0, true, 1.0);
            r.axis(0, 1.0);
        });
        pads.disconnect(&1, 2, &mut out);
        let names: Vec<&str> = out
            .iter()
            .filter_map(|o| match o {
                Out::Button { name, .. } | Out::Axis { name, .. } => Some(name.as_str()),
                _ => None,
            })
            .collect();
        assert_eq!(names, ["button_0", "axis_0", "button_0", "axis_0"], "numbered when read, and when let go");
    }

    #[test]
    fn every_pad_is_read_in_turn_each_under_its_own_handle() {
        let mut pads: Pads<u32, f32> = Pads::new();
        let mut out = Vec::new();
        pads.connect(1, XBOX, 0.5, &mut out);
        pads.connect(2, XBOX, 0.0, &mut out); // at rest: says nothing
        pads.connect(3, "DualSense Wireless Controller", -1.0, &mut out);
        out.clear();
        pads.read_each(|| 8, &mut out, |kept, r| r.axis(0, *kept));
        let from: Vec<&str> = out.iter().map(Out::handle).collect();
        assert_eq!(from, [pads.handle(&1).unwrap(), pads.handle(&3).unwrap()]);
        assert!(out.iter().all(|o| matches!(o, Out::Axis { when: 8, .. })), "{out:?}");
    }

    #[test]
    fn a_backend_reads_from_what_it_keeps_with_the_pad() {
        // what the backend keeps (here two readings) is handed to the read, with the pad's state beside it
        let mut pads: Pads<u32, [f32; 2]> = Pads::new();
        let mut out = Vec::new();
        pads.connect(1, XBOX, [1.0, -1.0], &mut out);
        out.clear();
        pads.read(&1, || 3, &mut out, |kept, r| {
            r.axis(0, kept[0]);
            r.axis(1, kept[1]);
            kept[0] = 0.0;
        });
        assert_eq!(out.len(), 2);
        pads.read(&1, || 4, &mut out, |kept, r| r.axis(0, kept[0]));
        assert!(matches!(&out[2], Out::Axis { value, when: 4, .. } if *value == 0.0), "{out:?}");
    }
}
