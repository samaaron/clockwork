// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//! A short MIDI message to and from its `/clockwork/midi/*` OSC form, with no
//! allocation.
//!
//! The device subsystem (`clockwork-midi`) converts with `Vec`s on threads of
//! its own. A host that supplies the MIDI itself (a DAW handing a plugin its
//! events, a board reading a UART) has the bytes on the audio thread, each
//! with its frame, and wants them out on the audio thread too, so the
//! conversion is made there: into a buffer the caller owns, from a message
//! read in place.
//!
//! The forms are `clockwork-midi`'s schema exactly, and `tests/schema.rs`
//! holds the two together byte for byte:
//!
//! * in:  `/clockwork/midi/in/<kind> <port:s> <channel:i> <values:i…> [<when:t>]`
//! * out: `/clockwork/midi/out/<kind> <port:s> <channel:i> <values:i…> [<when:t>]`
//!
//! Channels are 1 to 16; an outbound channel of -1 is every channel. Short
//! messages only: the seven channel messages, and out, the four single-byte
//! transport messages and `raw` of up to three bytes. System exclusive is not
//! carried: it has no bound, and a store on the audio thread has one.

#![cfg_attr(not(test), no_std)]

pub mod ffi;

use clockwork_osc::wire::{self, Arg, Args, Message};
use clockwork_osc::{clockwork_sys, Timetag};

/// The longest message this crate carries.
pub const MAX_MIDI_BYTES: usize = 3;

const PREFIX_IN: &str = clockwork_sys!("midi/in/");
const PREFIX_OUT: &str = clockwork_sys!("midi/out/");

/// A short channel message as its inbound OSC form, written to `out`: the
/// bytes written, or `None` for bytes that are not one whole channel message
/// (a system message, a data byte first, one cut short), a port name with a
/// NUL in it, or a buffer too small. `when` is the moment the bytes arrived,
/// an OSC timetag, sent as a trailing `t`; 0 leaves it off.
///
/// A note-on of velocity 0 is a note-off, as `clockwork-midi` reads it.
pub fn encode_in(port: &str, midi: &[u8], when: u64, out: &mut [u8]) -> Option<usize> {
    let status = *midi.first()?;
    if !(0x80..0xF0).contains(&status) {
        return None;
    }
    let channel = i32::from(status & 0x0f) + 1;
    let d = |i: usize| midi.get(i).map(|b| i32::from(b & 0x7f));
    let (address, values, n): (&str, [i32; 2], usize) = match status & 0xf0 {
        0x80 => (clockwork_sys!("midi/in/note_off"), [d(1)?, d(2)?], 2),
        0x90 if d(2)? == 0 => (clockwork_sys!("midi/in/note_off"), [d(1)?, 0], 2),
        0x90 => (clockwork_sys!("midi/in/note_on"), [d(1)?, d(2)?], 2),
        0xA0 => (clockwork_sys!("midi/in/poly_pressure"), [d(1)?, d(2)?], 2),
        0xB0 => (clockwork_sys!("midi/in/control_change"), [d(1)?, d(2)?], 2),
        0xC0 => (clockwork_sys!("midi/in/program_change"), [d(1)?, 0], 1),
        0xD0 => (clockwork_sys!("midi/in/channel_pressure"), [d(1)?, 0], 1),
        _ => (clockwork_sys!("midi/in/pitch_bend"), [(d(2)? << 7) | d(1)?, 0], 1),
    };
    let written = wire::message(out, address, |w| {
        w.str(port)?.int(channel)?;
        values[..n].iter().try_for_each(|&v| w.int(v).map(drop))?;
        if when != 0 {
            w.timetag(Timetag::from_ntp(when))?;
        }
        Ok(())
    });
    written.ok().map(<[u8]>::len)
}

/// The ports a host supplies, as the port list's OSC form (`clockwork-midi`'s
/// `encode_ports`): `<nIn:i> [name:s enabled:i]* <nOut:i> [name:s enabled:i]*`,
/// at `/clockwork/midi/ports.reply` for an answer to one who asked and
/// `/clockwork/midi/ports` for a notice. A host's port is always enabled.
pub fn encode_ports(input: Option<&str>, output: Option<&str>, reply: bool, out: &mut [u8]) -> Option<usize> {
    fn named(p: Option<&str>) -> Option<&str> {
        p.filter(|s| !s.is_empty() && !s.as_bytes().contains(&0))
    }
    let address = if reply { clockwork_sys!("midi/ports.reply") } else { clockwork_sys!("midi/ports") };
    let written = wire::message(out, address, |w| {
        for port in [named(input), named(output)] {
            w.int(i32::from(port.is_some()))?;
            if let Some(name) = port {
                w.str(name)?.int(1)?;
            }
        }
        Ok(())
    });
    written.ok().map(<[u8]>::len)
}

/// An outbound send, read from its message in place.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Out<'a> {
    /// The port it names; `*` is every port.
    pub port: &'a str,
    /// The message. For `every_channel` its channel nibble is 0, and the same
    /// message goes to each of the 16.
    pub bytes: [u8; MAX_MIDI_BYTES],
    pub len: usize,
    pub every_channel: bool,
    /// A trailing timetag, if the sender put one on; 0 if not.
    pub when: u64,
}

/// The next argument as a number: any of OSC's four, as an int.
fn num(args: &mut Args<'_>) -> Option<i32> {
    args.next()?.i32()
}

/// An outbound send read from its OSC message, or `None` for anything else:
/// bytes that are not a whole OSC message, an address that is not a send this
/// crate carries (system exclusive, a port's `enable`), or a send whose
/// arguments cannot be read.
pub fn decode_out(osc: &[u8]) -> Option<Out<'_>> {
    let message = Message::parse(osc).ok()?;
    let kind = message.address().strip_prefix(PREFIX_OUT)?;
    let mut args = message.args();
    let port = args.next()?.str()?;
    let d7 = |v: i32| (v as u8) & 0x7f;
    let mut every_channel = false;
    let mut channel = |args: &mut Args<'_>| -> Option<u8> {
        // -1 is every channel, and so is 0: the schema's own sentinel for it.
        let c = num(args)?;
        every_channel = c == -1 || c as u8 == 0;
        Some(if every_channel { 0 } else { (c as u8).clamp(1, 16) - 1 })
    };
    let (bytes, len): ([u8; MAX_MIDI_BYTES], usize) = match kind {
        "note_on" => ([0x90 | channel(&mut args)?, d7(num(&mut args)?), d7(num(&mut args)?)], 3),
        "note_off" => ([0x80 | channel(&mut args)?, d7(num(&mut args)?), d7(num(&mut args)?)], 3),
        "poly_pressure" => ([0xA0 | channel(&mut args)?, d7(num(&mut args)?), d7(num(&mut args)?)], 3),
        "control_change" => ([0xB0 | channel(&mut args)?, d7(num(&mut args)?), d7(num(&mut args)?)], 3),
        "program_change" => ([0xC0 | channel(&mut args)?, d7(num(&mut args)?), 0], 2),
        "channel_pressure" => ([0xD0 | channel(&mut args)?, d7(num(&mut args)?), 0], 2),
        "pitch_bend" => {
            let c = channel(&mut args)?;
            let v = num(&mut args)?.clamp(0, 16383);
            ([0xE0 | c, (v & 0x7f) as u8, (v >> 7) as u8], 3)
        }
        "clock" => ([0xF8, 0, 0], 1),
        "start" => ([0xFA, 0, 0], 1),
        "continue" => ([0xFB, 0, 0], 1),
        "stop" => ([0xFC, 0, 0], 1),
        "raw" => {
            // Bytes as numbers, three at most; a blob, or more, is not carried.
            let mut bytes = [0u8; MAX_MIDI_BYTES];
            let mut len = 0;
            while let Some(v) = args.clone().next().and_then(Arg::i32) {
                args.next();
                *bytes.get_mut(len)? = v as u8;
                len += 1;
            }
            if len == 0 || matches!(args.clone().next(), Some(Arg::Blob(_))) {
                return None;
            }
            (bytes, len)
        }
        _ => return None,
    };
    // A timetag at the end is the send's own time; no other argument is one.
    let when = match args.last() {
        Some(Arg::TimeTag(t)) => t.ntp(),
        _ => 0,
    };
    Some(Out { port, bytes, len, every_channel, when })
}

/// An outbound send with the time it is for, read from either form a client
/// sends one in: the send itself, or `/clockwork/schedule <time> <the send>`,
/// which an engine holds to that time. `when` is the send's own trailing
/// timetag if it has one, as an engine reads it, and else the schedule's; 0
/// for a send with neither, which is for now. `None` for anything else.
pub fn decode_out_timed(osc: &[u8]) -> Option<Out<'_>> {
    let scheduled = clockwork_schedule::parse::parse(osc);
    if !scheduled.ok {
        return decode_out(osc);
    }
    let mut out = decode_out(scheduled.blob(osc))?;
    if out.when <= 1 {
        // 1 is OSC's "immediately": no time
        out.when = if scheduled.when.ntp() > 1 { scheduled.when.ntp() } else { 0 };
    }
    Some(out)
}

/// Both conversions over the same bytes, for the fuzzer and the corpus test:
/// as a port's message and as a client's send. What each makes of bytes it
/// takes is checked; bytes it does not take are refused without a panic.
pub fn exercise(data: &[u8]) {
    let mut out = [0u8; 160];
    if let Some(n) = encode_in("port", data, 1, &mut out) {
        assert!(n <= out.len() && n % 4 == 0, "an event is a whole OSC message");
        assert!(out.starts_with(PREFIX_IN.as_bytes()), "an event is under the inbound prefix");
    }
    if let Some(send) = decode_out(data) {
        assert!((1..=MAX_MIDI_BYTES).contains(&send.len), "a send is one short message");
        assert!(!send.every_channel || send.bytes[0] & 0x0f == 0, "a send to every channel names none");
    }
    if let Some(send) = decode_out_timed(data) {
        assert!((1..=MAX_MIDI_BYTES).contains(&send.len), "a timed send is one short message");
    }
}

#[cfg(test)]
mod corpus {
    // The device subsystem's corpus: the same client commands and port bytes
    // are what these conversions read.
    #[test]
    fn every_corpus_file_is_exercised() {
        let midi = concat!(env!("CARGO_MANIFEST_DIR"), "/../clockwork-midi");
        let n = clockwork_corpus::replay(midi, super::exercise);
        assert!(n > 0, "no corpus under rust/clockwork-midi/corpus");
    }
}

#[cfg(test)]
mod timed {
    use super::{decode_out, decode_out_timed};
    use clockwork_osc::wire::{Arg, Writer};
    use clockwork_osc::Timetag;

    fn message(address: &str, args: &[Arg<'_>]) -> Vec<u8> {
        let mut bytes = vec![0u8; 256];
        let mut w = Writer::new(&mut bytes, address).unwrap();
        for a in args {
            w.arg(*a).unwrap();
        }
        w.finish().to_vec()
    }
    fn note(when: Option<u64>) -> Vec<u8> {
        let mut args = vec![Arg::Str("daw"), Arg::Int(3), Arg::Int(60), Arg::Int(100)];
        if let Some(t) = when {
            args.push(Arg::TimeTag(Timetag::from_ntp(t)));
        }
        message("/clockwork/midi/out/note_on", &args)
    }
    const AT: u64 = 5000u64 << 32 | 0x8000_0000;

    #[test]
    fn a_send_alone_is_for_its_own_time_or_for_now() {
        let plain = note(None);
        let send = decode_out_timed(&plain).unwrap();
        assert_eq!((send.port, send.bytes, send.len, send.when), ("daw", [0x92, 60, 100], 3, 0));
        assert_eq!(decode_out_timed(&note(Some(AT))).unwrap().when, AT);
    }

    #[test]
    fn a_scheduled_send_is_for_the_schedules_time_whichever_way_it_is_written() {
        let inner = note(None);
        for time in [Arg::TimeTag(Timetag::from_ntp(AT)), Arg::Long(AT as i64), Arg::Double(5000.5)] {
            let wrapped = message("/clockwork/schedule", &[time, Arg::Blob(&inner)]);
            let send = decode_out_timed(&wrapped).unwrap();
            assert_eq!((send.port, send.bytes, send.len, send.when), ("daw", [0x92, 60, 100], 3, AT));
            // and it is not a send as it stands
            assert!(decode_out(&wrapped).is_none());
        }
    }

    #[test]
    fn a_scheduled_sends_own_time_is_the_one_an_engine_reads() {
        let inner = note(Some(AT + 7));
        let wrapped = message("/clockwork/schedule", &[Arg::TimeTag(Timetag::from_ntp(AT)), Arg::Blob(&inner)]);
        assert_eq!(decode_out_timed(&wrapped).unwrap().when, AT + 7);
        // scheduled for "immediately" (1), with no time of its own: for now
        let now = message("/clockwork/schedule", &[Arg::TimeTag(Timetag::from_ntp(1)), Arg::Blob(&note(None))]);
        assert_eq!(decode_out_timed(&now).unwrap().when, 0);
    }

    #[test]
    fn what_is_scheduled_and_is_not_a_send_is_refused() {
        let other = message("/clockwork/osc/send", &[Arg::Str("host"), Arg::Int(4560)]);
        let wrapped = message("/clockwork/schedule", &[Arg::TimeTag(Timetag::from_ntp(AT)), Arg::Blob(&other)]);
        assert!(decode_out_timed(&wrapped).is_none());
        assert!(decode_out_timed(&other).is_none());
        assert!(decode_out_timed(&wrapped[..wrapped.len() - 3]).is_none());
        assert!(decode_out_timed(b"").is_none());
    }
}
