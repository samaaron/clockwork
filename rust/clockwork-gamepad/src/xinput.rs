// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//! Windows backend: XInput, polled.
//!
//! Each of XInput's four slots is read with `XInputGetState` on the FFI
//! shell's poll thread, and what is read goes through the same shared
//! [`crate::pads`] as every other backend, so the `/clockwork/gamepad/in/*`
//! stream is the same.
//!
//! Nothing here starts a thread. gilrs's XInput backend, which this replaces,
//! starts a polling thread with no way to stop it. In a plugin that thread
//! was still running when the host unloaded the module, and the host crashed
//! (pluginval, 3 December 2026). With this backend, once the poll thread has
//! been stopped (ffi.rs) the gamepad subsystem has no thread left.
//!
//! What XInput does not give: a pad's own name, so every pad is "Xbox
//! Controller" (the name gilrs gave them, so handles stay as they were); and
//! the guide button, which `XInputGetState` leaves out, so there is no `mode`.

use crate::pads::Readings;

/// One reading of a pad: the fields of XInput's `XINPUT_GAMEPAD`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Reading {
    pub buttons: u16,
    pub left_trigger: u8,
    pub right_trigger: u8,
    pub left_x: i16,
    pub left_y: i16,
    pub right_x: i16,
    pub right_y: i16,
}

/// XInput's button bits (`XINPUT_GAMEPAD_*`), each with its canonical
/// [`crate::state::BUTTONS`] index.
const BUTTONS: [(u16, usize); 14] = [
    (0x1000, 0),  // A: south
    (0x2000, 1),  // B: east
    (0x4000, 2),  // X: west
    (0x8000, 3),  // Y: north
    (0x0100, 4),  // left shoulder
    (0x0200, 5),  // right shoulder
    (0x0020, 8),  // back: select
    (0x0010, 9),  // start
    (0x0040, 10), // left thumb
    (0x0080, 11), // right thumb
    (0x0001, 12), // d-pad up
    (0x0002, 13), // d-pad down
    (0x0004, 14), // d-pad left
    (0x0008, 15), // d-pad right
];

/// Tells `readings` everything in `reading`. The shared state turns what
/// changed into events, with its own deadzone and trigger thresholds, so none
/// of XInput's are applied here.
pub fn tell(reading: &Reading, readings: &mut Readings<'_>) {
    for (bit, idx) in BUTTONS {
        let pressed = reading.buttons & bit != 0;
        readings.button(idx, pressed, if pressed { 1.0 } else { 0.0 });
    }
    readings.button_value(6, f32::from(reading.left_trigger) / 255.0);
    readings.button_value(7, f32::from(reading.right_trigger) / 255.0);
    readings.axis(0, stick(reading.left_x));
    readings.axis(1, stick(reading.left_y));
    readings.axis(2, stick(reading.right_x));
    readings.axis(3, stick(reading.right_y));
}

/// A stick's reading as -1..=1. XInput's runs from -32768 to 32767, right and
/// up positive, which is the canonical direction, so there is no flip.
fn stick(v: i16) -> f32 {
    (f32::from(v) / 32767.0).max(-1.0)
}

#[cfg(windows)]
pub use device::GamepadIo;

#[cfg(windows)]
mod device {
    use std::convert::Infallible;
    use std::time::{Duration, Instant};

    use windows_sys::Win32::UI::Input::XboxController::{
        XInputGetState, XInputSetState, XINPUT_STATE, XINPUT_VIBRATION, XUSER_MAX_COUNT,
    };

    use super::{tell, Reading};
    use crate::io::Out;
    use crate::pads::Pads;

    const SLOTS: usize = XUSER_MAX_COUNT as usize;
    const NAME: &str = "Xbox Controller";
    /// A slot with no pad is asked about once in this many polls: about once
    /// a second at the poll thread's pace. `XInputGetState` takes far longer
    /// for an empty slot than for one with a pad, since it looks for devices.
    const EMPTY_SLOT_EVERY: u32 = 250;

    /// The pads in XInput's slots, by slot. Same interface as the other
    /// backends' `GamepadIo`.
    pub struct GamepadIo {
        pads: Pads<u32>,
        /// XInput's packet number for each slot's last reading: it changes
        /// only when the pad's state does.
        packet: [u32; SLOTS],
        /// When each slot's rumble is to stop, for one started with a duration.
        rumble_until: [Option<Instant>; SLOTS],
        tick: u32,
    }

    impl GamepadIo {
        /// `Result` so the poll loop is the same code for every backend; this
        /// one has nothing that can fail.
        pub fn open() -> Result<Self, Infallible> {
            Ok(GamepadIo { pads: Pads::new(), packet: [0; SLOTS], rumble_until: [None; SLOTS], tick: 0 })
        }

        /// The poll thread is stopping: every motor is turned off.
        pub fn close(mut self) {
            self.rumble_stop("*");
        }

        /// Paces at `timeout`, then reads each slot. The first poll asks
        /// every slot, so the pads already there are told at once.
        pub fn poll(&mut self, timeout: Duration) -> Vec<Out> {
            std::thread::sleep(timeout);
            let mut out = Vec::new();
            for slot in 0..XUSER_MAX_COUNT {
                let here = self.pads.contains(&slot);
                if !here && self.tick % EMPTY_SLOT_EVERY != 0 {
                    continue;
                }
                match read(slot) {
                    Some((packet, reading)) => {
                        let arrived = !here && self.pads.connect(slot, NAME, (), &mut out);
                        if arrived || packet != self.packet[slot as usize] {
                            self.packet[slot as usize] = packet;
                            // XInput keeps a pad's state and hands over no events, so the
                            // moment a change was seen is when it is read.
                            self.pads.read(&slot, clockwork_osc::now_timetag, &mut out, |(), readings| tell(&reading, readings));
                        }
                    }
                    None if here => {
                        self.pads.disconnect(&slot, clockwork_osc::now_timetag(), &mut out);
                        self.rumble_until[slot as usize] = None;
                    }
                    None => {}
                }
            }
            self.tick = self.tick.wrapping_add(1);
            out
        }

        /// Starts rumble, or starts it again. `strong` is the left,
        /// low-frequency motor and `weak` the right, high-frequency one.
        /// `duration_ms <= 0` plays until `rumble_stop`.
        pub fn rumble(&mut self, pad: &str, strong: f32, weak: f32, duration_ms: i32) {
            let speed = |m: f32| (m.clamp(0.0, 1.0) * f32::from(u16::MAX)) as u16;
            let slots: Vec<u32> = self.pads.named(pad).copied().collect();
            for slot in slots {
                vibrate(slot, speed(strong), speed(weak));
                self.rumble_until[slot as usize] =
                    (duration_ms > 0).then(|| Instant::now() + Duration::from_millis(duration_ms as u64));
            }
        }

        pub fn rumble_stop(&mut self, pad: &str) {
            let slots: Vec<u32> = self.pads.named(pad).copied().collect();
            for slot in slots {
                vibrate(slot, 0, 0);
                self.rumble_until[slot as usize] = None;
            }
        }

        /// Stops the rumble whose duration has passed. Called every poll, so
        /// it reads the clock only when a rumble has a duration.
        pub fn expire_rumble(&mut self) {
            if self.rumble_until.iter().all(Option::is_none) {
                return;
            }
            let now = Instant::now();
            for slot in 0..XUSER_MAX_COUNT {
                if self.rumble_until[slot as usize].is_some_and(|until| now >= until) {
                    vibrate(slot, 0, 0);
                    self.rumble_until[slot as usize] = None;
                }
            }
        }
    }

    /// The slot's packet number and reading, or None when no pad is in it.
    fn read(slot: u32) -> Option<(u32, Reading)> {
        let mut state = XINPUT_STATE::default();
        // SAFETY: `state` is a valid XINPUT_STATE for XInput to fill, and
        // `slot` is below XUSER_MAX_COUNT.
        let status = unsafe { XInputGetState(slot, &mut state) };
        // ERROR_SUCCESS; anything else (ERROR_DEVICE_NOT_CONNECTED) is no pad.
        (status == 0).then(|| {
            let pad = state.Gamepad;
            let reading = Reading {
                buttons: pad.wButtons,
                left_trigger: pad.bLeftTrigger,
                right_trigger: pad.bRightTrigger,
                left_x: pad.sThumbLX,
                left_y: pad.sThumbLY,
                right_x: pad.sThumbRX,
                right_y: pad.sThumbRY,
            };
            (state.dwPacketNumber, reading)
        })
    }

    /// Sets the slot's two motors. A pad that has gone, or has no motors, is
    /// left: rumble is best-effort.
    fn vibrate(slot: u32, left: u16, right: u16) {
        let vibration = XINPUT_VIBRATION { wLeftMotorSpeed: left, wRightMotorSpeed: right };
        // SAFETY: `vibration` is a valid XINPUT_VIBRATION, read only for the
        // length of the call, and `slot` is below XUSER_MAX_COUNT.
        let _ = unsafe { XInputSetState(slot, &vibration) };
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::io::Out;
    use crate::pads::Pads;
    use crate::state::Edge;

    /// What a pad says when its reading goes from `before` to `after`.
    fn said(before: Reading, after: Reading) -> Vec<Out> {
        let mut pads: Pads<u32> = Pads::new();
        let mut out = Vec::new();
        pads.connect(0, "Xbox Controller", (), &mut out);
        pads.read(&0, || 0, &mut out, |(), r| tell(&before, r));
        out.clear();
        pads.read(&0, || 7, &mut out, |(), r| tell(&after, r));
        out
    }

    fn buttons(out: &[Out]) -> Vec<(String, bool, f32, Edge)> {
        out.iter()
            .filter_map(|o| match o {
                Out::Button { name, pressed, value, edge, .. } => Some((name.clone(), *pressed, *value, *edge)),
                _ => None,
            })
            .collect()
    }

    fn axes(out: &[Out]) -> Vec<(String, f32)> {
        out.iter()
            .filter_map(|o| match o {
                Out::Axis { name, value, .. } => Some((name.clone(), *value)),
                _ => None,
            })
            .collect()
    }

    #[test]
    fn a_pad_is_known_by_the_name_gilrs_gave_xinput_pads() {
        let mut pads: Pads<u32> = Pads::new();
        let mut out = Vec::new();
        pads.connect(0, "Xbox Controller", (), &mut out);
        assert_eq!(out, [Out::Arrived { handle: "xbox_controller".into() }]);
    }

    #[test]
    fn each_xinput_button_is_its_canonical_button_down_then_up() {
        let named = [
            (0x1000, "south"), (0x2000, "east"), (0x4000, "west"), (0x8000, "north"),
            (0x0100, "left_shoulder"), (0x0200, "right_shoulder"), (0x0020, "select"), (0x0010, "start"),
            (0x0040, "left_thumb"), (0x0080, "right_thumb"),
            (0x0001, "dpad_up"), (0x0002, "dpad_down"), (0x0004, "dpad_left"), (0x0008, "dpad_right"),
        ];
        assert_eq!(named.len(), BUTTONS.len());
        for (bit, name) in named {
            let down = said(Reading::default(), Reading { buttons: bit, ..Reading::default() });
            assert_eq!(buttons(&down), [(name.to_string(), true, 1.0, Edge::Press)], "bit {bit:#06x}");
            assert!(axes(&down).is_empty(), "bit {bit:#06x}");
            let up = said(Reading { buttons: bit, ..Reading::default() }, Reading::default());
            assert_eq!(buttons(&up), [(name.to_string(), false, 0.0, Edge::Release)], "bit {bit:#06x}");
        }
    }

    #[test]
    fn every_bit_xinput_documents_is_mapped_and_the_guide_bit_is_not() {
        let mapped: u16 = BUTTONS.iter().fold(0, |all, (bit, _)| all | bit);
        assert_eq!(mapped, 0xF3FF);   // XINPUT_GAMEPAD_*: all but 0x0400 (guide) and 0x0800 (unused)
        let guide = said(Reading::default(), Reading { buttons: 0x0400, ..Reading::default() });
        assert!(guide.is_empty(), "{guide:?}");
    }

    #[test]
    fn a_trigger_is_a_button_with_a_value_pressed_only_when_pulled_far_enough() {
        let part = said(Reading::default(), Reading { left_trigger: 102, ..Reading::default() });
        // 102 of 255 is 0.4, which the shared state rounds to its nearest step of 1/127
        assert_eq!(buttons(&part), [("left_trigger".to_string(), false, 51.0 / 127.0, Edge::Change)]);
        let full = said(Reading::default(), Reading { right_trigger: 255, ..Reading::default() });
        assert_eq!(buttons(&full), [("right_trigger".to_string(), true, 1.0, Edge::Press)]);
    }

    #[test]
    fn sticks_are_right_and_up_positive_from_minus_one_to_one() {
        let right_up = said(Reading::default(), Reading { left_x: 32767, left_y: 32767, ..Reading::default() });
        assert_eq!(axes(&right_up), [("left_x".to_string(), 1.0), ("left_y".to_string(), 1.0)]);
        // -32768 is one step past -32767: still -1, not below it
        let left_down = said(Reading::default(), Reading { right_x: -32768, right_y: -32768, ..Reading::default() });
        assert_eq!(axes(&left_down), [("right_x".to_string(), -1.0), ("right_y".to_string(), -1.0)]);
        // a stick at rest reads a little off centre: inside the shared deadzone, so nothing is said
        let at_rest = said(Reading::default(), Reading { left_x: 900, left_y: -1200, ..Reading::default() });
        assert!(at_rest.is_empty(), "{at_rest:?}");
    }

    #[test]
    fn the_same_reading_twice_says_nothing() {
        let held = Reading { buttons: 0x1000, left_trigger: 255, left_x: 20000, ..Reading::default() };
        assert!(said(held, held).is_empty());
    }
}
