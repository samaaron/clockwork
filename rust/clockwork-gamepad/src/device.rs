// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron
//! gilrs-backed device IO: its events told to the shared [`crate::pads`], and
//! best-effort rumble.
//!
//! Pads are addressed by their normalised handle (see
//! `clockwork_osc::normalize`), assigned at connect time and stable for the
//! life of the connection (a later disconnect of a duplicate-named pad never
//! renames a live one). All of this runs on the FFI shell's poll thread —
//! gilrs itself never touches the audio thread.

use std::sync::Mutex;
use std::time::{Duration, Instant};

use gilrs::ff::{BaseEffect, BaseEffectType, Effect, EffectBuilder, Replay, Ticks};
use gilrs::{Axis, Button, EventType, GamepadId, Gilrs};

use crate::io::Out;
use crate::pads::Pads;
use clockwork_osc::timetag_of;

struct RumbleSlot {
    id: GamepadId,
    effect: Effect,
    deadline: Option<Instant>,
}

/// Owns the gilrs context, the pads by gilrs's ids, and any live rumble effects.
pub struct GamepadIo {
    gilrs: Gilrs,
    pads: Pads<GamepadId>,
    rumble: Vec<RumbleSlot>,
    /// The pads already there when this started, told on the first poll.
    arrived: Vec<Out>,
}

/// The context the last poll thread left when it stopped, for the next one.
/// gilrs starts a hotplug thread of its own with no way to stop it, so a
/// context dropped and made again would leave that thread and its file
/// descriptors behind every time. So one is made per process, and it is
/// handed from each poll thread to the next.
static PARKED: Mutex<Option<GamepadIo>> = Mutex::new(None);

impl GamepadIo {
    /// The context for a poll thread that is starting: the one the last
    /// left, or a new one. The error is boxed: `gilrs::Error` is a large
    /// enum, and the one caller only checks for it.
    pub fn open() -> Result<Self, Box<gilrs::Error>> {
        let mut io = match PARKED.lock().unwrap().take() {
            Some(mut io) => {
                // What happened while no poll thread ran is not news: the
                // pads here now are told below.
                while io.gilrs.next_event().is_some() {}
                io
            }
            None => GamepadIo { gilrs: Gilrs::new()?, pads: Pads::new(), rumble: Vec::new(), arrived: Vec::new() },
        };
        // Seed pads that were already connected at startup (gilrs also queues
        // Connected events for these on some platforms; connecting a pad
        // already here does nothing, so both paths are safe).
        let ids: Vec<GamepadId> = io.gilrs.gamepads().map(|(id, _)| id).collect();
        let mut arrived = Vec::new();
        for id in ids {
            io.connect_pad(id, &mut arrived);
        }
        io.arrived = arrived;
        Ok(io)
    }

    /// The poll thread is stopping: rumble stops, the pads are forgotten
    /// (the next poll thread tells the ones there are then), and the
    /// context is kept for it.
    pub fn close(mut self) {
        self.rumble_stop("*");
        self.pads = Pads::new();
        self.arrived.clear();
        *PARKED.lock().unwrap() = Some(self);
    }

    /// Drain pending gilrs events into [`Out`]s, blocking up to `timeout` for
    /// the first one so the poll thread idles in the OS instead of spinning.
    /// The pads there at the start are told first, without waiting.
    pub fn poll(&mut self, timeout: Duration) -> Vec<Out> {
        let mut out = std::mem::take(&mut self.arrived);
        let mut next = if out.is_empty() { self.gilrs.next_event_blocking(Some(timeout)) } else { self.gilrs.next_event() };
        while let Some(ev) = next {
            self.translate(ev.id, ev.event, timetag_of(ev.time), &mut out);
            next = self.gilrs.next_event();
        }
        out
    }

    fn translate(&mut self, id: GamepadId, ev: EventType, when: u64, out: &mut Vec<Out>) {
        match ev {
            EventType::Connected => {
                self.connect_pad(id, out);
            }
            EventType::Disconnected => {
                if self.pads.disconnect(&id, when, out).is_some() {
                    self.rumble.retain(|s| s.id != id);
                }
            }
            // Edge events carry no value: the shared state lands them at the
            // value the button holds (PadState::set_button_held).
            EventType::ButtonPressed(b, _) => {
                if let Some(idx) = button_index(b) {
                    self.pads.read(&id, || when, out, |_, r| r.button_held(idx, true));
                }
            }
            EventType::ButtonReleased(b, _) => {
                if let Some(idx) = button_index(b) {
                    self.pads.read(&id, || when, out, |_, r| r.button_held(idx, false));
                }
            }
            EventType::ButtonChanged(b, value, _) => {
                if let Some(idx) = button_index(b) {
                    self.pads.read(&id, || when, out, |_, r| r.button_value(idx, value));
                }
            }
            EventType::AxisChanged(a, value, _) => {
                if let Some(idx) = axis_index(a) {
                    self.pads.read(&id, || when, out, |_, r| r.axis(idx, value));
                }
            }
            // Repeats are filter-generated (we install none); Dropped is
            // explicitly "ignore me"; FF completion needs no action.
            EventType::ButtonRepeated(..)
            | EventType::Dropped
            | EventType::ForceFeedbackEffectCompleted => {}
            // EventType is non_exhaustive.
            _ => {}
        }
    }

    /// A newly-connected pad, under the name gilrs has for it. False if the
    /// pad was already known, or has gone again.
    fn connect_pad(&mut self, id: GamepadId, out: &mut Vec<Out>) -> bool {
        let Some(gamepad) = self.gilrs.connected_gamepad(id) else { return false };
        let name = gamepad.name().to_string();
        self.pads.connect(id, &name, (), out)
    }

    /// Start (or retrigger) rumble. Best-effort: pads without force feedback
    /// are skipped. `duration_ms <= 0` plays until `rumble_stop`.
    pub fn rumble(&mut self, pad: &str, strong: f32, weak: f32, duration_ms: i32) {
        let targets: Vec<GamepadId> = self.pads.named(pad).copied().collect();
        for id in targets {
            self.rumble.retain(|s| s.id != id); // drop = stop previous
            if !self.gilrs.connected_gamepad(id).map(|g| g.is_ff_supported()).unwrap_or(false) {
                continue;
            }
            let magnitude = |m: f32| (m.clamp(0.0, 1.0) * f32::from(u16::MAX)) as u16;
            // A short Replay repeated infinitely is continuous output; the
            // duration is enforced by `expire_rumble` dropping the effect.
            let scheduling = Replay { play_for: Ticks::from_ms(50), ..Default::default() };
            let built = EffectBuilder::new()
                .add_effect(BaseEffect {
                    kind: BaseEffectType::Strong { magnitude: magnitude(strong) },
                    scheduling,
                    ..Default::default()
                })
                .add_effect(BaseEffect {
                    kind: BaseEffectType::Weak { magnitude: magnitude(weak) },
                    scheduling,
                    ..Default::default()
                })
                .gamepads(&[id])
                .finish(&mut self.gilrs);
            if let Ok(effect) = built {
                if effect.play().is_ok() {
                    let deadline = (duration_ms > 0)
                        .then(|| Instant::now() + Duration::from_millis(duration_ms as u64));
                    self.rumble.push(RumbleSlot { id, effect, deadline });
                }
            }
        }
    }

    pub fn rumble_stop(&mut self, pad: &str) {
        let ids: Vec<GamepadId> = self.pads.named(pad).copied().collect();
        self.rumble.retain(|s| {
            let stop = ids.contains(&s.id);
            if stop {
                let _ = s.effect.stop();
            }
            !stop
        });
    }

    /// Stop rumble effects whose duration has elapsed. Called every poll tick,
    /// so bail before the clock read in the (usual) no-rumble case.
    pub fn expire_rumble(&mut self) {
        if self.rumble.is_empty() {
            return;
        }
        let now = Instant::now();
        self.rumble.retain(|s| {
            let expired = s.deadline.is_some_and(|d| now >= d);
            if expired {
                let _ = s.effect.stop();
            }
            !expired
        });
    }
}

/// gilrs Button → canonical [`crate::state::BUTTONS`] index. gilrs's
/// `LeftTrigger`/`RightTrigger` are the *shoulder bumpers* (L1/R1) and
/// `*Trigger2` the analog triggers (L2/R2) — mapped here onto the W3C names so
/// web and native agree. `C`/`Z`/`Unknown` have no canonical slot.
fn button_index(b: Button) -> Option<usize> {
    Some(match b {
        Button::South => 0,
        Button::East => 1,
        Button::West => 2,
        Button::North => 3,
        Button::LeftTrigger => 4,   // L1
        Button::RightTrigger => 5,  // R1
        Button::LeftTrigger2 => 6,  // L2
        Button::RightTrigger2 => 7, // R2
        Button::Select => 8,
        Button::Start => 9,
        Button::LeftThumb => 10,
        Button::RightThumb => 11,
        Button::DPadUp => 12,
        Button::DPadDown => 13,
        Button::DPadLeft => 14,
        Button::DPadRight => 15,
        Button::Mode => 16,
        _ => return None,
    })
}

fn axis_index(a: Axis) -> Option<usize> {
    Some(match a {
        Axis::LeftStickX => 0,
        Axis::LeftStickY => 1,
        Axis::RightStickX => 2,
        Axis::RightStickY => 3,
        Axis::DPadX => 4,
        Axis::DPadY => 5,
        _ => return None, // LeftZ/RightZ/Unknown: no stable cross-platform meaning
    })
}

