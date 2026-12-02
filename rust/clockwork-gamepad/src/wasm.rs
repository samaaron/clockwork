// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron
//! wasm-bindgen surface for the web gamepad boundary: the browser's pads
//! (`web.rs`) put across to the main-thread JS `GamepadManager`, which reads
//! the Gamepad API (`navigator.getGamepads()`), drives a pad's actuator, and
//! does nothing else. Native I/O lives in `device` / `gc` / `ffi` instead.
#![cfg(target_arch = "wasm32")]

use wasm_bindgen::prelude::*;

use crate::schema::{decode_out, OutCommand};
use crate::web::{framed, framed_refusal, BrowserPads};

/// The pads a page has ([`BrowserPads`]). What there is to send comes back
/// as one `Uint8Array` of packets one after another ([`framed`]): a byte for
/// each one's kind (0 an event, 1 the devices), its length in four bytes, low
/// byte first, then its bytes. Nothing to send is `undefined`, with no array
/// made, which is most looks.
#[wasm_bindgen]
#[derive(Default)]
pub struct WebPads {
    inner: BrowserPads,
}

#[wasm_bindgen]
impl WebPads {
    #[wasm_bindgen(constructor)]
    pub fn new() -> WebPads {
        WebPads::default()
    }

    /// One pad the browser lists, as it is at `when` (an OSC timetag, a BigInt
    /// in JS): `Gamepad.index` and `.id`, whether `.mapping` is "standard",
    /// `.buttons[i].pressed` and `.value` for each button, and `.axes`.
    #[allow(clippy::too_many_arguments)]
    pub fn pad(&mut self, index: u32, id: &str, standard: bool, pressed: &[u8], values: &[f64], axes: &[f64], when: u64) {
        self.inner.pad(index, id, standard, pressed, values, axes, when);
    }

    /// The look is over: every pad not told in it has left. What there is to
    /// send.
    pub fn end(&mut self, when: u64) -> Option<Vec<u8>> {
        framed(&self.inner.end(when))
    }

    /// A verb a client sent (`/clockwork/gamepad/…`, its OSC bytes). What it
    /// comes to is said here, by the reader and the rule every host uses
    /// ([`BrowserPads::verb`]); the page sends on what comes back, framed as
    /// [`end`](Self::end)'s is: the devices to tell (kind 1), an answer for
    /// whoever asked (kind 2), the verb itself when it is for a pad's actuator
    /// (kind 3: decode it with [`gamepad_out_decode`]), or the reason it is
    /// refused (kind 4, as text). `undefined` for a verb taken with nothing to
    /// send.
    pub fn verb(&mut self, osc: &[u8]) -> Option<Vec<u8>> {
        match self.inner.verb(osc) {
            Ok(packet) => framed(&packet.into_iter().collect::<Vec<_>>()),
            Err(refusal) => Some(framed_refusal(refusal)),
        }
    }

    /// Each pad's handle and whether it is heard, flat: `[handle, true, …]`.
    pub fn rows(&self) -> Vec<JsValue> {
        self.inner.rows().into_iter().flat_map(|(handle, enabled)| [JsValue::from_str(&handle), JsValue::from_bool(enabled)]).collect()
    }

    /// The browser's indexes of the pads a client means by `pad` (`"*"`: all).
    pub fn named(&self, pad: &str) -> Vec<u32> {
        self.inner.named(pad)
    }

    /// The handle of the pad in the browser's slot `index`.
    pub fn handle(&self, index: u32) -> Option<String> {
        self.inner.handle(index).map(str::to_string)
    }

    pub fn is_empty(&self) -> bool {
        self.inner.is_empty()
    }
}

/// A `/clockwork/gamepad/out/*` OSC packet → a flat command array for the JS layer to
/// hand to `Gamepad.vibrationActuator`:
/// `["rumble", pad, strong, weak, durationMs]` or `["rumble_stop", pad]`.
/// `None` for any other verb ([`WebPads::verb`] answers those).
#[wasm_bindgen]
pub fn gamepad_out_decode(osc: &[u8]) -> Option<Vec<JsValue>> {
    match decode_out(osc).ok()? {
        OutCommand::Rumble { pad, strong, weak, duration_ms } => Some(vec![
            JsValue::from_str("rumble"),
            JsValue::from_str(&pad),
            JsValue::from_f64(strong as f64),
            JsValue::from_f64(weak as f64),
            JsValue::from_f64(duration_ms as f64),
        ]),
        OutCommand::RumbleStop { pad } => Some(vec![
            JsValue::from_str("rumble_stop"),
            JsValue::from_str(&pad),
        ]),
        _ => None,
    }
}
