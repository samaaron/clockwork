// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron
//! Device-name normalisation + de-duplication.
//!
//! Port names come from the OS (or the browser) with spaces and characters that
//! are unsafe inside an OSC address. We normalise them to a stable, OSC-safe,
//! lowercase token: sp_midi's `safeOscString`, and then tidied (no underscore
//! at either end, no two together), then suffix
//! duplicates (`_2`, `_3`, …) so every device has a unique handle. The handle is
//! the identifier clients use in `/clockwork/midi/*` / `/clockwork/gamepad/*` messages, so it must
//! be stable and reproducible across enumerations.

#[allow(unused_imports)]
use alloc::{borrow::ToOwned, boxed::Box, format, string::{String, ToString}, vec, vec::Vec};

/// Characters that are unsafe in an OSC address (or reserved by a client's
/// `:`-delimited names) are replaced with `_`. So is a NUL, which would end
/// the OSC string a handle is sent as.
const UNSAFE: &[char] = &[' ', '#', '*', ',', '/', '?', '[', ']', '{', '}', ':', '\0'];

/// Normalise one raw port name: lowercase, with each unsafe character an
/// underscore, and tidy, since a handle is what a person types into their code:
/// no underscore at either end and no two together, whether an unsafe
/// character made them or they were the device's own. A name with nothing else
/// in it is `unnamed`. A tidy name comes back as it went in.
pub fn safe_osc_name(raw: &str) -> String {
    let mut name = String::with_capacity(raw.len());
    for c in raw.chars() {
        if c == '_' || UNSAFE.contains(&c) {
            // one between words, and none before the first
            if !name.is_empty() && !name.ends_with('_') {
                name.push('_');
            }
        } else {
            name.extend(c.to_lowercase());
        }
    }
    if name.ends_with('_') {
        name.pop();
    }
    if name.is_empty() {
        name.push_str("unnamed");
    }
    name
}

/// A raw OS port name paired with its normalised, de-duplicated handle.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PortInfo {
    pub raw: String,
    pub normalized: String,
}

/// Normalise a list of raw port names, suffixing duplicates so each handle is
/// unique. A name first claims its bare normalised form; later collisions take
/// the lowest free `_2`, `_3`, … suffix.
///
/// Uniqueness is checked against the set of handles already issued — NOT by
/// stripping `_<n>` off prior names. Stripping conflates a device whose real
/// name normalises to e.g. `midi_2` with the dedup suffix of `midi`, which can
/// hand two physical devices the same handle (the wrong device then gets
/// addressed by `/clockwork/midi/*`, and their per-port clock timelines merge).
pub fn normalize_ports(raw_names: &[String]) -> Vec<PortInfo> {
    let mut out: Vec<PortInfo> = Vec::with_capacity(raw_names.len());
    let mut used: alloc::collections::BTreeSet<String> = alloc::collections::BTreeSet::new();
    for raw in raw_names {
        let handle = assign_handle(raw, |h| used.contains(h));
        used.insert(handle.clone());
        out.push(PortInfo {
            raw: raw.clone(),
            normalized: handle,
        });
    }
    out
}

/// Assign one handle for a raw device name against an arbitrary taken-set: the
/// OSC-safe name, or the lowest free `_2`/`_3`… suffix while `taken` claims it.
/// This is the single home of the dedup rule above — [`normalize_ports`] uses
/// it for batch enumeration (MIDI), and the gamepad subsystem (native + web)
/// for incremental connects, so a handle means the same device everywhere.
pub fn assign_handle(raw_name: &str, taken: impl Fn(&str) -> bool) -> String {
    let base = safe_osc_name(raw_name);
    let mut handle = base.clone();
    let mut n = 2;
    while taken(&handle) {
        handle = format!("{base}_{n}");
        n += 1;
    }
    handle
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn normalises_unsafe_chars() {
        assert_eq!(safe_osc_name("USB Keyboard 1"), "usb_keyboard_1");
        assert_eq!(safe_osc_name("MIDI*Port#3"), "midi_port_3");
    }

    // A handle is what a person types into their code ("/midi:<port>:1/note_on",
    // "/gamepad:<pad>/button/south"), so it reads as words joined by single
    // underscores, whatever the system put around and between them.
    #[test]
    fn a_name_is_tidy_no_underscore_at_either_end_and_no_two_together() {
        assert_eq!(safe_osc_name("Arturia: BeatStep/Pro"), "arturia_beatstep_pro");
        assert_eq!(safe_osc_name("Xbox Bluetooth Gamepad "), "xbox_bluetooth_gamepad");
        assert_eq!(safe_osc_name("  Pad  One  "), "pad_one");
        // the device's own underscores are tidied as the ones made here are
        assert_eq!(safe_osc_name("My__Own_Name_"), "my_own_name");
        assert_eq!(safe_osc_name("a_b"), "a_b");
        // a name with nothing in it but what is unsafe still gets one a person can type
        assert_eq!(safe_osc_name(""), "unnamed");
        assert_eq!(safe_osc_name(" :/ "), "unnamed");
        assert_eq!(safe_osc_name("___"), "unnamed");
        // a tidy name is left as it is, so a handle given back in is the same handle
        for name in ["usb_keyboard_1", "arturia_beatstep_pro", "xbox_bluetooth_gamepad", "unnamed", "pad_2"] {
            assert_eq!(safe_osc_name(name), name);
        }
    }

    // A handle goes out as an OSC string, which ends at its first NUL: a name
    // with one in it would be written cut short, or not at all.
    #[test]
    fn a_nul_in_a_name_is_replaced_so_a_handle_can_always_be_written() {
        assert_eq!(safe_osc_name("Pad\0One"), "pad_one");
        let mut buf = [0u8; 32];
        assert!(crate::wire::message(&mut buf, "/x", |w| w.str(&safe_osc_name("\0a\0")).map(drop)).is_ok());
    }

    #[test]
    fn assign_handle_dedups_against_taken() {
        let taken = ["pad", "pad_2"];
        assert_eq!(assign_handle("Pad", |h| taken.contains(&h)), "pad_3");
        assert_eq!(assign_handle("Other", |h| taken.contains(&h)), "other");
    }

    #[test]
    fn dedups_duplicates() {
        let raw = vec![
            "Launchpad".to_string(),
            "Launchpad".to_string(),
            "Launch pad".to_string(), // normalises to "launch_pad"
            "Launchpad".to_string(),
        ];
        let got = normalize_ports(&raw);
        assert_eq!(got[0].normalized, "launchpad");
        assert_eq!(got[1].normalized, "launchpad_2");
        assert_eq!(got[2].normalized, "launch_pad");
        assert_eq!(got[3].normalized, "launchpad_3");
    }

    #[test]
    fn a_real_numeric_name_does_not_collide_with_a_dedup_suffix() {
        // "MIDI 2" normalises to "midi_2". A naive dedup that strips "_2" would
        // treat the next "MIDI" as a duplicate of "midi" and also hand it
        // "midi_2" — two devices, one handle. Each handle must be unique.
        let raw = vec![
            "MIDI 2".to_string(), // -> midi_2
            "MIDI".to_string(),   // -> midi   (NOT midi_2)
            "MIDI".to_string(),   // -> midi_3 (midi and midi_2 both taken)
        ];
        let got = normalize_ports(&raw);
        assert_eq!(got[0].normalized, "midi_2");
        assert_eq!(got[1].normalized, "midi");
        assert_eq!(got[2].normalized, "midi_3");
    }

    #[test]
    fn handles_are_always_unique() {
        // Whatever the inputs (including names that look like dedup suffixes),
        // no two devices ever share a handle.
        let raw = vec![
            "Port".to_string(),
            "Port".to_string(),
            "Port 2".to_string(),
            "Port_2".to_string(),
            "Port".to_string(),
            "Port 3".to_string(),
        ];
        let got = normalize_ports(&raw);
        let handles: std::collections::HashSet<_> =
            got.iter().map(|p| p.normalized.clone()).collect();
        assert_eq!(handles.len(), raw.len(), "every handle must be distinct");
    }
}
