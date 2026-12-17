// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//! An engine in your process (`src/clockwork_embed.h`): boot it on the
//! device, or attach and render it yourself, and get a client either way.

use core::ffi::c_char;

use crate::client::{ClockworkClient, ClockworkStatus};
use crate::profile::ClockworkProfile;

/// The handle. Opaque; one per engine.
#[repr(C)]
pub struct ClockworkEmbed {
    _private: [u8; 0],
}

/// A member of a clock group that has no engine. Opaque.
#[repr(C)]
pub struct ClockworkClockMember {
    _private: [u8; 0],
}

/// A MIDI outlet of a clock group. Opaque.
#[repr(C)]
pub struct ClockworkMidiOutlet {
    _private: [u8; 0],
}

/// An outlet's messages that came out after their time, the ones lost because it held too many, and the ones it
/// missed while it was idle.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct ClockworkMidiOutletCounts {
    pub late: u64,
    pub dropped: u64,
    pub missed: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct ClockworkEmbedConfig {
    /// `size_of::<ClockworkEmbedConfig>()`, for later fields.
    pub struct_bytes: u32,
    /// boot: 0 takes the device's; attach: required.
    pub sample_rate: f64,
    /// Frames per engine block; 0 = the platform default.
    pub block_size: u32,
    /// Ceilings. boot: 0 = what the device has.
    pub input_channels: u32,
    pub output_channels: u32,
    /// attach: the largest `frames` you will pass to render; 0 = 4096.
    pub max_render_frames: u32,
    /// boot: the name the OS shows; null = the product's.
    pub app_name: *const c_char,
    /// boot: a device to open by name; null = the default.
    pub device: *const c_char,
    /// The arena's sizes; null = the target's own. One no arena can hold is
    /// refused with `E_ARG` (`clockwork_profile_check` says why).
    pub profile: *const ClockworkProfile,
    /// [`CLOCKWORK_EMBED_NO_INPUT`], or 0.
    pub flags: u32,
    /// boot: the driver (device type) to open on, by the name the platform
    /// reports — "Windows Audio", "DirectSound", "ASIO", "CoreAudio",
    /// "PipeWire", "JACK", "ALSA"; null = the platform's default. Resolved
    /// as a host's `--audio-driver` is: exact, else a unique
    /// case-insensitive match; an unresolvable name keeps the default with
    /// a warning. ASIO needs `device` too.
    pub driver: *const c_char,
    /// The assets area (docs/MEMORY.md): where a client stages bulk for the
    /// guest, a sample above all. Address space, its pages taken only as they
    /// are written. 0 = the target's default (`CLOCKWORK_EMBED_ASSETS_BYTES`),
    /// none on a board and on the web.
    pub assets_bytes: u32,
    /// The returns area: bulk the guest hands back. As `assets_bytes`.
    pub returns_bytes: u32,
    /// The guest's options, as the text it reads (scsynth's: one `name=value`
    /// a line), under `GUEST_CONFIG_SIZE` bytes; null = the guest's defaults.
    pub guest_config: *const c_char,
    /// attach only. 0: the engine clock follows the wall clock. Non-zero:
    /// the engine clock is `time_origin_ntp + frames_rendered / sample_rate`
    /// and the wall clock is not used.
    pub time_origin_ntp: f64,
    /// Attach only. 0: this engine keeps its own clock and timeline.
    /// Otherwise the engines attached in this process with the same number
    /// keep one clock and start from one timeline (`clockwork_embed.h`).
    pub clock_group: u64,
}

/// What a booted engine is running on — the driver and device that opened
/// (not necessarily what was asked for), rate, hardware callback, block,
/// channels, latencies. Fixed-size strings: nothing here has a lifetime.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct ClockworkEmbedDevice {
    /// `size_of::<ClockworkEmbedDevice>()`, for later fields.
    pub struct_bytes: u32,
    pub driver: [c_char; 64],
    pub device: [c_char; 256],
    pub sample_rate: f64,
    /// The hardware callback, in frames.
    pub buffer_frames: u32,
    /// The engine's block, as `clockwork_embed_block_size`.
    pub block_frames: u32,
    pub input_channels: u32,
    pub output_channels: u32,
    pub output_latency_frames: u32,
    pub input_latency_frames: u32,
}

impl ClockworkEmbedDevice {
    /// Zeroed but for `struct_bytes`, ready to be filled.
    pub const fn new() -> Self {
        Self {
            struct_bytes: core::mem::size_of::<Self>() as u32,
            driver: [0; 64],
            device: [0; 256],
            sample_rate: 0.0,
            buffer_frames: 0,
            block_frames: 0,
            input_channels: 0,
            output_channels: 0,
            output_latency_frames: 0,
            input_latency_frames: 0,
        }
    }
    /// The driver's name, as far as it is valid UTF-8.
    pub fn driver_str(&self) -> &str {
        Self::field_str(&self.driver)
    }
    /// The device's name, as far as it is valid UTF-8.
    pub fn device_str(&self) -> &str {
        Self::field_str(&self.device)
    }
    fn field_str(f: &[c_char]) -> &str {
        // SAFETY: `f` is a live array of `c_char`, which has `u8`'s size and
        // alignment, and the view is exactly its length; nothing is written.
        let bytes: &[u8] = unsafe { core::slice::from_raw_parts(f.as_ptr().cast::<u8>(), f.len()) };
        let n = bytes.iter().position(|b| *b == 0).unwrap_or(bytes.len());
        core::str::from_utf8(&bytes[..n]).unwrap_or("")
    }
}

impl Default for ClockworkEmbedDevice {
    fn default() -> Self {
        Self::new()
    }
}

/// A short MIDI message a host's port was sent, at a frame of the render just
/// done (`clockwork_embed_midi_out`).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct ClockworkEmbedMidi {
    /// From the first frame of the render just done.
    pub frame: u32,
    pub bytes: [u8; 3],
    pub length: u8,
}

/// What a host's own MIDI lost (`clockwork_embed_midi_stats`).
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ClockworkEmbedMidiStats {
    /// `size_of::<ClockworkEmbedMidiStats>()`, for later fields.
    pub struct_bytes: u32,
    /// Handed in with the store full.
    pub in_dropped: u64,
    /// Sent with the store full.
    pub out_dropped: u64,
    /// Sent for a time that had passed.
    pub out_late: u64,
    /// Copies for MIDI outlets lost because an outlet held too many.
    pub outlet_dropped: u64,
    /// Copies a MIDI outlet missed because it was idle.
    pub outlet_missed: u64,
    /// MIDI outlets with channels that were idle at this engine's last channel message.
    pub outlets_idle: u32,
}

impl ClockworkEmbedMidiStats {
    /// Every count zero, and `struct_bytes` set.
    pub const fn new() -> Self {
        Self {
            struct_bytes: core::mem::size_of::<Self>() as u32,
            in_dropped: 0,
            out_dropped: 0,
            out_late: 0,
            outlet_dropped: 0,
            outlet_missed: 0,
            outlets_idle: 0,
        }
    }
}

impl Default for ClockworkEmbedMidiStats {
    fn default() -> Self { Self::new() }
}

/// boot: open the device for output only. `input_channels` cannot say this —
/// its 0 means "what the device has" — and a host that never reads input
/// should not open it: a microphone permission prompt on macOS, a second
/// stream on its own clock on DirectSound.
pub const CLOCKWORK_EMBED_NO_INPUT: u32 = 1;

impl ClockworkEmbedConfig {
    /// A config with every field zero or null but `struct_bytes`.
    pub const fn new() -> Self {
        Self {
            struct_bytes: core::mem::size_of::<Self>() as u32,
            sample_rate: 0.0,
            block_size: 0,
            input_channels: 0,
            output_channels: 0,
            max_render_frames: 0,
            app_name: core::ptr::null(),
            device: core::ptr::null(),
            profile: core::ptr::null(),
            flags: 0,
            driver: core::ptr::null(),
            assets_bytes: 0,
            returns_bytes: 0,
            guest_config: core::ptr::null(),
            time_origin_ntp: 0.0,
            clock_group: 0,
        }
    }
}

impl Default for ClockworkEmbedConfig {
    fn default() -> Self { Self::new() }
}

unsafe extern "C" {
    pub fn clockwork_embed_boot(config: *const ClockworkEmbedConfig, status: *mut ClockworkStatus) -> *mut ClockworkEmbed;
    pub fn clockwork_embed_attach(config: *const ClockworkEmbedConfig, status: *mut ClockworkStatus) -> *mut ClockworkEmbed;
    pub fn clockwork_embed_reconfigure(h: *mut ClockworkEmbed, config: *const ClockworkEmbedConfig) -> ClockworkStatus;
    pub fn clockwork_embed_client(h: *mut ClockworkEmbed) -> *mut ClockworkClient;
    pub fn clockwork_embed_sample_rate(h: *const ClockworkEmbed) -> f64;
    pub fn clockwork_embed_block_size(h: *const ClockworkEmbed) -> u32;
    pub fn clockwork_embed_device(h: *const ClockworkEmbed, out: *mut ClockworkEmbedDevice) -> ClockworkStatus;
    pub fn clockwork_embed_render(
        h: *mut ClockworkEmbed,
        out: *const *mut f32, out_channels: u32,
        input: *const *const f32, in_channels: u32,
        frames: u32,
    ) -> u32;
    /// The thread that renders, before the render it is true in: what a host
    /// with a transport of its own says of it, each for `frame`, counted from
    /// the next render's first frame (clockwork_host_transport.h). `how` is
    /// `CLOCKWORK_BEAT_REQUEST` or `CLOCKWORK_BEAT_FORCE` (`crate::lanes`).
    /// E_ARG for a booted handle, or a value the timeline cannot take.
    pub fn clockwork_embed_tempo(h: *mut ClockworkEmbed, bpm: f64, frame: u32) -> ClockworkStatus;
    pub fn clockwork_embed_meter(h: *mut ClockworkEmbed, num: i32, den: i32, frame: u32) -> ClockworkStatus;
    pub fn clockwork_embed_playing(h: *mut ClockworkEmbed, playing: core::ffi::c_int, frame: u32) -> ClockworkStatus;
    pub fn clockwork_embed_beat(h: *mut ClockworkEmbed, beat: f64, how: u32, frame: u32) -> ClockworkStatus;
    pub fn clockwork_embed_stamp(h: *mut ClockworkEmbed, seconds: f64) -> ClockworkStatus;
    pub fn clockwork_embed_time(h: *const ClockworkEmbed, frames: u32) -> f64;
    /// A member of clock group `clock_group` with no engine (clockwork_embed.h).
    /// join and leave: not the thread that renders. Null with `status`: E_ARG
    /// for group 0, a rate or an origin that is not one; E_NOMEM.
    pub fn clockwork_clock_member_join(clock_group: u64, sample_rate: f64, origin_ntp: f64, status: *mut ClockworkStatus) -> *mut ClockworkClockMember;
    pub fn clockwork_clock_member_leave(member: *mut ClockworkClockMember);
    /// The thread that renders, once at the start of each render: the group's
    /// time for the render's first frame, NTP seconds, or 0 for a render the
    /// member is not on the group's clock in.
    pub fn clockwork_clock_member_render(member: *mut ClockworkClockMember, stamp_seconds: f64, frames: u32) -> f64;
    pub fn clockwork_clock_member_time(member: *const ClockworkClockMember, frames: u32) -> f64;
    /// A host with MIDI of its own names its ports, one in and one out
    /// (null for none), once after attach and before the first render.
    /// E_ARG for a booted handle or a name no port could have.
    pub fn clockwork_embed_midi_ports(h: *mut ClockworkEmbed, input: *const c_char, output: *const c_char) -> ClockworkStatus;
    /// The thread that renders, before the render: one whole channel message
    /// from the host's port for `frame`, counted from the next render's
    /// first frame. E_ARG for no port in or bytes that are not one message;
    /// E_FULL for more than the engine holds between blocks.
    pub fn clockwork_embed_midi_in(h: *mut ClockworkEmbed, bytes: *const u8, length: u32, frame: u32) -> ClockworkStatus;
    /// The thread that renders, after a render: what was sent to the host's
    /// port and came due in it, copied to `events`, up to `capacity`; the
    /// number copied, which are then gone.
    pub fn clockwork_embed_midi_out(h: *mut ClockworkEmbed, events: *mut ClockworkEmbedMidi, capacity: u32) -> u32;
    pub fn clockwork_embed_midi_stats(h: *const ClockworkEmbed, stats: *mut ClockworkEmbedMidiStats) -> ClockworkStatus;
    /// A MIDI outlet (clockwork_embed.h): a member of clock group `clock_group` with no engine, which gives its
    /// host the channel messages the clients of the group's engines send them on its channels, each on the frame of its
    /// time. An engine attached with a clock group makes the copies: a host hands an outlet nothing.
    /// render is the thread that renders'; the rest is any other thread's.
    pub fn clockwork_midi_outlet_join(clock_group: u64, sample_rate: f64, origin_ntp: f64, status: *mut ClockworkStatus) -> *mut ClockworkMidiOutlet;
    pub fn clockwork_midi_outlet_rate(outlet: *mut ClockworkMidiOutlet, sample_rate: f64) -> ClockworkStatus;
    pub fn clockwork_midi_outlet_leave(outlet: *mut ClockworkMidiOutlet);
    /// The channels it sends: bit 0 is channel 1.
    pub fn clockwork_midi_outlet_set_channels(outlet: *mut ClockworkMidiOutlet, channels: u16);
    pub fn clockwork_midi_outlet_channels(outlet: *const ClockworkMidiOutlet) -> u16;
    /// The host says it has stopped rendering the outlet, until it next does: an idle outlet is sent no copies. Any
    /// thread. One whose host stops without saying so is idle after a second of the group's clock.
    pub fn clockwork_midi_outlet_idle(outlet: *mut ClockworkMidiOutlet);
    pub fn clockwork_midi_outlet_render(outlet: *mut ClockworkMidiOutlet, stamp_seconds: f64, frames: u32, events: *mut ClockworkEmbedMidi, capacity: u32) -> u32;
    pub fn clockwork_midi_outlet_counts(outlet: *const ClockworkMidiOutlet) -> ClockworkMidiOutletCounts;
    /// Watched, an outlet is told of every channel message copied from its group's engines, and seen gives the ones
    /// whose time its renders have reached.
    pub fn clockwork_midi_outlet_watch(outlet: *mut ClockworkMidiOutlet, watched: core::ffi::c_int);
    pub fn clockwork_midi_outlet_seen(outlet: *mut ClockworkMidiOutlet, seen: *mut ClockworkEmbedMidi, capacity: u32) -> u32;
    pub fn clockwork_embed_close(h: *mut ClockworkEmbed);
}
