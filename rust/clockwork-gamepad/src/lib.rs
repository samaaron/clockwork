// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron
//! clockwork game-controller subsystem.
//!
//! A gamepad subsystem within clockwork, structured like the MIDI one
//! (`clockwork-midi`). It compiles to two shapes from one codebase:
//!
//! * a **native rlib** folded into the `clockwork-native` staticlib linked
//!   into the C++ engine (gilrs on Linux, XInput on Windows, Apple's
//!   GameController framework on macOS), and
//! * a **wasm-bindgen module** loaded by the main-thread clockwork JS, where
//!   the web Gamepad API lives.
//!
//! The logic here is shared across both targets: the `/clockwork/gamepad/*`
//! [`schema`], the canonical button/axis names and per-pad diffing in
//! [`state`], the pads there are with the events they make ([`pads`],
//! [`io`]), and the browser's pads as a page tells them ([`web`]). So an event
//! for the same physical input is identical on web and native, and a backend
//! only reads hardware.

pub mod io;
pub mod pads;
pub mod schema;
pub mod state;
pub mod web;

pub use schema::{
    decode_out, encode_axis, encode_button, encode_devices, encode_devices_reply, OutCommand,
};
pub use state::{axis_name, button_name, Edge, PadEvent, PadState, AXES, BUTTONS};

// Name normalisation is shared with clockwork-midi.
pub use clockwork_osc::normalize;

// Device IO + FFI run on an OS poll thread (native): gilrs on Linux, XInput
// read directly on Windows (gilrs's XInput backend keeps a thread that
// cannot be stopped), and Apple's GameController framework on macOS (Apple's
// drivers claim modern pads, so gilrs's IOKit backend never sees their input
// there). The web boundary exposes the same shared core to JS via
// wasm-bindgen; Gamepad API I/O is done in JS.
#[cfg(all(not(target_arch = "wasm32"), not(target_os = "macos"), not(windows)))]
pub mod device;
#[cfg(target_os = "macos")]
pub mod gc;
// On Windows, and wherever the tests run: what it makes of a reading is plain
// arithmetic, tested on every platform.
#[cfg(any(windows, test))]
pub mod xinput;
#[cfg(not(target_arch = "wasm32"))]
pub mod ffi;
#[cfg(target_arch = "wasm32")]
pub mod wasm;

// The platform's GamepadIo backend, selected once for all consumers
// (ffi.rs, examples).
#[cfg(all(not(target_arch = "wasm32"), not(target_os = "macos"), not(windows)))]
pub use device as backend;
#[cfg(target_os = "macos")]
pub use gc as backend;
#[cfg(windows)]
pub use xinput as backend;

/// The byte seam of this crate, for the fuzzer and the corpus test: a
/// client's `/clockwork/gamepad/*` command ([`schema::decode_out`]).
pub fn exercise(data: &[u8]) {
    let _ = schema::decode_out(data);
}

#[cfg(test)]
mod corpus {
    #[test]
    fn every_corpus_file_is_exercised() {
        let n = clockwork_corpus::replay(env!("CARGO_MANIFEST_DIR"), super::exercise);
        assert!(n > 0, "no corpus under rust/clockwork-gamepad/corpus");
    }
}
