// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * clockwork_embed.h — an engine in your process, in one call.
 *
 * Two ways to bring one up, and the same handle either way:
 *
 *   clockwork_embed_boot    clockwork opens the audio device and ticks itself
 *                           from the device callback. For an application.
 *   clockwork_embed_attach  nothing is opened; YOU tick, from whatever hands
 *                           you buffers — a DAW's process callback, a
 *                           worklet, a test — through clockwork_embed_render.
 *
 * Above the boot line the two are identical: clockwork_embed_client hands
 * back a client (clockwork_client.h) over the engine's memory, and sending,
 * polling, taps, metrics and the scope is the client's. A product
 * that plays the same piece as an app and as a plugin writes its playing
 * once, against the client, and only the boot differs.
 *
 * ── Rendering, for a host that ticks ──────────────────────────────────────
 * The engine renders fixed blocks (clockwork_embed_block_size); a host's
 * buffers are any size. render() keeps two small FIFOs so a call for N
 * frames is answered with N frames whatever N is: host input is queued,
 * blocks are ticked as output is needed, and rendered audio is served from
 * the queue. Output is exact and immediate — frame 0 of the first call is
 * frame 0 of the first block. Input arrives at the engine up to one block
 * late (a block must be full to tick it; the first is padded with silence),
 * which is the price of any-size buffers and the same on every DAW plugin
 * ever written.
 *
 * The engine clock has two modes, chosen at attach with time_origin_ntp.
 * By default it follows the wall clock, read once per block, which suits a
 * host playing live. With time_origin_ntp set it is computed from the frame
 * count only, which suits offline rendering and tests: the timestamps are
 * the same whether the host renders faster or slower than real time.
 *
 * ── Engines side by side ──────────────────────────────────────────────────
 * Each handle has an engine of its own (a core, clockwork_core.h): its own
 * memory, client and stream, independent of every other in the process. A
 * wasm build and an ESP-IDF board hold one engine per process, and refuse a
 * second (CLOCKWORK_E_PERM).
 *
 * Pure C. Boot needs the device layer (CLOCKWORK_DEVICE); a build without
 * one answers CLOCKWORK_E_ABSENT and attach still works.
 */
#pragma once
#include <stdint.h>
#include "clockwork_client.h"
#include "clockwork_profile.h"
#include "clockwork_host_transport.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ClockworkEmbed ClockworkEmbed;

typedef struct ClockworkEmbedConfig {
    uint32_t    struct_bytes;      /* sizeof(ClockworkEmbedConfig), for later fields */
    double      sample_rate;       /* boot: 0 takes the device's; attach: required */
    uint32_t    block_size;        /* frames per engine block; 0 = the platform default */
    uint32_t    input_channels;    /* ceilings. boot: 0 = what the device has */
    uint32_t    output_channels;   /* attach: what you will render, at most */
    uint32_t    max_render_frames; /* attach: the largest `frames` you will pass to render; 0 = 4096 */
    const char* app_name;          /* boot: the name the OS shows; NULL = the product's */
    const char* device;            /* boot: a device to open by name; NULL = the default */
    const ClockworkProfile* profile; /* the arena's sizes (clockwork_profile.h); NULL = the target's
                                    * own. One no arena can hold is refused with E_ARG: ask
                                    * clockwork_profile_check why. */
    uint32_t    flags;             /* CLOCKWORK_EMBED_* below, or 0 */
    const char* driver;            /* boot: the driver (device type) to open on — the names the
                                    * platform reports: "Windows Audio", "DirectSound", "ASIO",
                                    * "CoreAudio", "PipeWire", "JACK", "ALSA"; NULL = the platform's
                                    * default. Resolved as a host's --audio-driver is: the exact
                                    * name, else a unique case-insensitive match; a name that
                                    * resolves to nothing keeps the default with a warning rather
                                    * than refusing to boot. ASIO needs `device` as well. */
    uint32_t    assets_bytes;      /* the assets area (docs/MEMORY.md): where a client stages bulk
                                    * for the guest, a sample above all, read in place. Address
                                    * space, its pages taken only as they are written, so a host
                                    * sizes it for the most it will hold at once. 0 = the target's
                                    * default: CLOCKWORK_EMBED_ASSETS_BYTES (memory_profile.h),
                                    * which is none on a board and on the web. */
    uint32_t    returns_bytes;     /* the returns area: bulk the guest hands back (a recording);
                                    * as assets_bytes, with CLOCKWORK_EMBED_RETURNS_BYTES */
    const char* guest_config;      /* the guest's options, as the text it reads (scsynth's: one
                                    * `name=value` a line), at most GUEST_CONFIG_SIZE bytes with its
                                    * NUL, else E_ARG; NULL = the guest's own defaults. An option
                                    * the guest refuses is its refusal to start: E_NO_INSTANCE. */
    double      time_origin_ntp;   /* attach only. 0: the engine clock follows the wall clock.
                                    * Non-zero: the engine clock is
                                    *   time_origin_ntp + frames_rendered / sample_rate
                                    * and the wall clock is not used, so the output is the same at
                                    * any render speed. Use it for offline rendering and tests.
                                    * clockwork_embed_reconfigure does not reset it: the clock
                                    * continues from its current value. */
    uint64_t    clock_group;       /* attach only. 0: this engine keeps its own clock and timeline.
                                    * Otherwise the engines attached in this process with the same
                                    * number keep ONE clock and start from ONE timeline, as the
                                    * instances of a plugin in a DAW want: they then hear the same
                                    * words from the host for the same frames, so their timelines
                                    * stay the same, and they agree to the sample whether or not
                                    * the host plays.
                                    *
                                    * The clock is a count of frames from an epoch: the first
                                    * engine's to render, from the latest origin among the engines
                                    * attached by then, so that no engine's time goes back. An
                                    * engine that joins is put on that count, at the frame the
                                    * others are at in the cycle it is first rendered in, and takes
                                    * their timeline as it then is. Every engine's time for a frame
                                    * is then the same number, and their blocks start on the same
                                    * frames. To find its cycle a joining engine's first render is
                                    * silence, and so are the frames of its second before the
                                    * count's next block. It does the same again when it has not
                                    * been rendered while the others were. From attach until then
                                    * its time is the others' as it was at attach, standing still,
                                    * so its own time_origin_ntp is used only while the group's
                                    * count has not started.
                                    *
                                    * A grouped engine counts frames, as with time_origin_ntp, and
                                    * with no origin given takes the wall clock at attach. */
} ClockworkEmbedConfig;

/* What a booted engine is actually running on: the driver and device that
 * opened (which may not be what was asked for — see `driver` above), the
 * rate, the hardware callback in frames, the engine's block, channels and
 * latencies. Fixed-size strings so nothing here has a lifetime. */
typedef struct ClockworkEmbedDevice {
    uint32_t struct_bytes;         /* sizeof(ClockworkEmbedDevice), for later fields */
    char     driver[64];           /* "Windows Audio", "CoreAudio", ... */
    char     device[256];          /* the output device's name */
    double   sample_rate;
    uint32_t buffer_frames;        /* the hardware callback */
    uint32_t block_frames;         /* the engine's block, as clockwork_embed_block_size */
    uint32_t input_channels;
    uint32_t output_channels;
    uint32_t output_latency_frames;
    uint32_t input_latency_frames;
} ClockworkEmbedDevice;

/* Fill `out` for a booted handle. E_ARG for an attached one (it has no
 * device: the host renders) or a struct too small to fill; `out` is zeroed
 * first either way. */
ClockworkStatus clockwork_embed_device(const ClockworkEmbed* h, ClockworkEmbedDevice* out);

/* boot: open the device for output only. `input_channels` cannot say this —
 * its 0 means "what the device has" — and a host that never reads input
 * should not open it: on macOS that is a microphone permission prompt, and
 * on DirectSound a second stream on its own clock beside the output's. */
#define CLOCKWORK_EMBED_NO_INPUT 1u

/* attach: game controllers. A booted engine answers /clockwork/gamepad/ and
 * tells its client what the machine's controllers do, on its control pass.
 * With this an attached engine does the same, by the same code: the audio
 * thread hands the control side the gamepad verbs it cannot answer itself,
 * and they are answered off the audio thread, on a thread the engine starts
 * at attach. Everything else an attached engine is asked stays where it was:
 * the clock, what a client asks to be told and a host's MIDI are answered in
 * the render, in order with the audio. Without it an attached engine refuses
 * gamepad verbs, as one in a build with no gamepad subsystem does with it.
 *
 * The controllers are read on one thread for every engine in the process. It
 * starts with the first engine that takes them, and closing the last such
 * engine stops it and waits for it to end. On Windows and macOS nothing of
 * the gamepad subsystem is running after that, so a host that has closed its
 * engines can unload the module. On Linux the gamepad library (gilrs) keeps a
 * hotplug thread that cannot be stopped, so a module that has taken game
 * controllers there must stay loaded. */
#define CLOCKWORK_EMBED_GAMEPAD 2u

/* attach, with a control side (CLOCKWORK_EMBED_GAMEPAD): the host runs the
 * control pass itself, with clockwork_embed_control_pass, and the engine
 * starts no thread for it. For a host that owns its threads, and for one that
 * renders from the frame count (time_origin_ntp), where what is answered
 * when must not depend on a thread's timing. */
#define CLOCKWORK_EMBED_HOST_CONTROL 4u

/* Bring an engine up on the audio device and let it tick itself. NULL with
 * `status` on refusal: E_ABSENT when this build has no device layer, E_PERM
 * where a process holds one engine and has it, E_ARG for a config it cannot
 * read, E_NO_INSTANCE when the guest did not start (as for attach, below). */
ClockworkEmbed* clockwork_embed_boot(const ClockworkEmbedConfig* config, ClockworkStatus* status);

/* Bring an engine up with no device: you render. NULL with `status` on
 * refusal: E_PERM where a process holds one engine and has it; E_ARG for a
 * config or profile it cannot read; E_NO_INSTANCE when the guest did not
 * start — one instance more than the guest allows a process
 * (DspInfo::instances), or a guest that refused — with the reason on the
 * core's log; E_NOMEM when the engine's memory could not be laid out. */
ClockworkEmbed* clockwork_embed_attach(const ClockworkEmbedConfig* config, ClockworkStatus* status);

/* Change an attached engine's rate, block or channels and keep the engine:
 * what a plugin host does between deactivating an instance and activating
 * it again. Not while render runs. The engine does the least that gets it
 * back where it was (docs/RESTARTS.md): at the rate it had, the instance
 * carries on; at another it takes, it is told; otherwise it is rebuilt.
 * Its assets and returns areas, and what they hold, and the guest's options
 * stay as attached: the config's own are not read.
 * E_ARG for a booted handle (its device is the engine's own) or a config it
 * cannot read. Closing the handle instead ends the engine. */
ClockworkStatus clockwork_embed_reconfigure(ClockworkEmbed* h, const ClockworkEmbedConfig* config);

/* The client over this engine. Owned by the handle: do not close it. */
ClockworkClient* clockwork_embed_client(ClockworkEmbed* h);

/* The geometry the engine actually runs at. */
double   clockwork_embed_sample_rate(const ClockworkEmbed* h);
uint32_t clockwork_embed_block_size(const ClockworkEmbed* h);

/* Render `frames` frames: `out[c][0..frames)` for c < out_channels is
 * filled, `in[c][0..frames)` for c < in_channels is consumed (either may be
 * NULL with a count of 0). Channels past the configured ceilings are
 * silence out and ignored in. Audio-thread safe: no allocation, no lock.
 * Returns the frames rendered, which is `frames` unless the handle was
 * booted (a device host renders itself) — then 0. */
/* The host's own time for the next render's first frame, in seconds on any
 * clock that every engine in the clock group is given readings of: the stamp
 * a host hands a plugin with each block, where it hands one. An engine uses
 * it only to tell which of the host's audio cycles a render is in, when it
 * joins its group's clock. Not said, the engine reads the system's monotonic
 * clock as the render is called, which finds the cycle in a host that calls
 * its engines for a cycle one straight after another. E_ARG for a stamp that
 * is not a time (below 0, or not a number). The audio thread's. */
ClockworkStatus clockwork_embed_stamp(ClockworkEmbed* h, double seconds);

/* Frame-count mode (time_origin_ntp, clock_group): the engine's time for the
 * frame `frames` after the next one this host will be handed. 0 is that next
 * frame; the size of a render is the time the render ends at. It is the
 * engine's own clock, read and not worked out again by the host: an engine
 * that joins a clock group is put on the group's count of frames, which is
 * not the frames its own host has been handed. 0 for an engine that follows
 * the wall clock, and for no handle. */
double clockwork_embed_time(const ClockworkEmbed* h, uint32_t frames);

/* A member of a clock group that has no engine: for a part of a host that
 * renders beside the group's engines and needs their time for its frames,
 * and nothing else of an engine (a plugin that only passes on what an engine
 * in the same host sends it). It keeps the group's clock by the rules an
 * engine does (clock_group, above): it starts the count if it is the first
 * to render, finds its cycle over two renders when it joins a count that is
 * running, and finds it again when it has not been rendered while the others
 * were. It has no timeline and no blocks.
 *
 * join: not the audio thread's. `origin_ntp` is the time its count starts
 * from if it is the first to render: 0 takes the wall clock now. NULL with
 * `status`: E_ARG for group 0, or a rate or an origin that is not one;
 * E_NOMEM.
 * leave: not while render runs. NULL is nothing to leave.
 *
 * render: the audio thread's, once at the start of each of the host's
 * renders, with the frames the host asks for. `stamp_seconds` is the host's
 * own time for the render, as clockwork_embed_stamp takes it: 0 or below
 * reads the monotonic clock. Returns the group's time for the render's first
 * frame, NTP seconds: the number an engine of the group has for that frame.
 * 0 for a render the member is not on the clock in: the first after it
 * joins a count that is running, and the first after the others have gone on
 * without it.
 *
 * time: the member's time for the frame `frames` after the next its host
 * will render, as clockwork_embed_time is an engine's. 0 for no member. */
typedef struct ClockworkClockMember ClockworkClockMember;
ClockworkClockMember* clockwork_clock_member_join(uint64_t clock_group, double sample_rate, double origin_ntp,
                                                  ClockworkStatus* status);
void   clockwork_clock_member_leave(ClockworkClockMember* member);
double clockwork_clock_member_render(ClockworkClockMember* member, double stamp_seconds, uint32_t frames);
double clockwork_clock_member_time(const ClockworkClockMember* member, uint32_t frames);

uint32_t clockwork_embed_render(ClockworkEmbed* h,
                                float* const* out, uint32_t out_channels,
                                const float* const* in, uint32_t in_channels,
                                uint32_t frames);

/* A host with a transport of its own (a DAW) says it before the render it is
 * true in, from the thread that calls render: its tempo, its time signature,
 * whether it plays, and where its beat is, in quarter notes, by
 * CLOCKWORK_BEAT_REQUEST or CLOCKWORK_BEAT_FORCE (clockwork_host_transport.h).
 * It is one more source of the session's timeline, as a Link peer is: it
 * says its transport with every render, so what another sets lasts until it
 * does, and what it never says is left as it is. A host that never says
 * anything has no transport, and the timeline is at its default. Each is for
 * `frame`, counted from the first frame of the next render, and the timeline
 * takes it from that frame, whatever the host's buffers and the engine's
 * block. One of each is held between renders: said again before the render,
 * the later is the one. What is the timeline's already moves nothing. No
 * allocation, no lock. E_ARG, and nothing said: a booted handle; a tempo
 * that is no number above 0; a time signature no bar can be built from; a
 * beat that is no number, or a way of saying it that is neither. */
ClockworkStatus clockwork_embed_tempo(ClockworkEmbed* h, double bpm, uint32_t frame);
ClockworkStatus clockwork_embed_meter(ClockworkEmbed* h, int32_t num, int32_t den, uint32_t frame);
ClockworkStatus clockwork_embed_playing(ClockworkEmbed* h, int playing, uint32_t frame);
ClockworkStatus clockwork_embed_beat(ClockworkEmbed* h, double beat, uint32_t how, uint32_t frame);

/* A host with MIDI of its own (a DAW handing a plugin its events) supplies
 * the ports: one in and one out, named once after attach and before the
 * first render (NULL for none; at most 63 bytes, not empty). They are ports
 * like a device's: in the port list ("/clockwork/midi/ports/list"), an event
 * from one indistinguishable from a device's, a send to one named as any
 * port is. E_ARG, and nothing named: a booted handle (its ports are the
 * devices'), or a name no port could have.
 *
 * IN. One whole channel message (2 or 3 bytes, status first) for `frame`,
 * counted from the first frame of the next render, said before that render
 * from the thread that calls it, as the transport is. It reaches the client
 * that asked for MIDI ("/clockwork/midi/notify/subscribe"), and a guest that
 * asked for events, as "/clockwork/midi/in/<kind> <port> <channel>
 * <values…> <when>", with `when` the time of that frame whatever the host's
 * buffers and the engine's block. It is sent on by the engine's next block,
 * so it arrives up to a block after its frame, as input audio does. No
 * allocation, no lock. E_ARG, and nothing handed in: no port in, or bytes
 * that are not one channel message (system exclusive is not carried).
 * E_FULL: more than the engine holds between blocks (256), counted.
 *
 * OUT. A client's send to the port ("/clockwork/midi/out/<kind> <port>
 * <channel> <values…>", the port by its name or "*"), in a bundle for the
 * time it should sound, is held to that time by the engine. After each
 * render, clockwork_embed_midi_out copies out what came due in it, in the
 * order of their times, each with its frame counted from that render's
 * first: up to `capacity`, the number copied, and those are then gone; call
 * again for more. A send whose time had passed comes out at the first frame
 * it can, and is counted late. More than is kept (256 a block, 1024 not yet
 * asked for) is dropped, and counted. What a host does not ask for stays,
 * and comes out at frame 0 of the render it next asks after. No allocation,
 * no lock. */
typedef struct ClockworkEmbedMidi {
    uint32_t frame;      /* from the first frame of the render just done */
    uint8_t  bytes[3];
    uint8_t  length;
} ClockworkEmbedMidi;
typedef struct ClockworkEmbedMidiStats {
    uint32_t struct_bytes;  /* sizeof(ClockworkEmbedMidiStats), for later fields */
    uint64_t in_dropped;    /* handed in with the store full */
    uint64_t out_dropped;   /* sent with the store full */
    uint64_t out_late;      /* sent for a time that had passed */
    uint64_t outlet_dropped; /* copies for MIDI outlets lost because an outlet held too many */
    uint64_t outlet_missed;  /* copies a MIDI outlet missed because it was idle */
    uint32_t outlets_idle;   /* MIDI outlets with channels that were idle at this engine's last channel message */
} ClockworkEmbedMidiStats;
ClockworkStatus clockwork_embed_midi_ports(ClockworkEmbed* h, const char* in, const char* out);
ClockworkStatus clockwork_embed_midi_in(ClockworkEmbed* h, const uint8_t* bytes, uint32_t length, uint32_t frame);
uint32_t        clockwork_embed_midi_out(ClockworkEmbed* h, ClockworkEmbedMidi* events, uint32_t capacity);
/* E_ARG for a booted handle or a struct too small to fill. */
ClockworkStatus clockwork_embed_midi_stats(const ClockworkEmbed* h, ClockworkEmbedMidiStats* stats);

/* ── MIDI outlets ────────────────────────────────────────────────────────────
 *
 * A host gives a plugin one MIDI output, and some hosts give it no choice of
 * channel: what the plugin sends on sixteen channels reaches another track
 * as one stream. An outlet is how a second plugin in the same host gets
 * round that. It has no engine. It is a member of a clock group
 * (clockwork_clock_member_join), set to some MIDI channels, and its render
 * gives its own host what the clients of the group's engines sent them on
 * those channels, each message on the frame its engine gives it. What an
 * engine sends its own host (clockwork_embed_midi_out) is as it is with no
 * outlet.
 *
 * AN OUTLET
 * join, rate, leave: not the audio thread's, and rate and leave not while
 * render runs. join's arguments and refusals are clockwork_clock_member_join's.
 * rate: the host's rate changed. An outlet has no channels until it is set
 * some.
 * set_channels: the channels it sends, bit 0 for channel 1. Any thread. What
 * it already holds for a channel taken away still comes out.
 * render: the audio thread's, once at the start of each of the host's
 * renders, as clockwork_clock_member_render is. Copies into `events` the
 * messages due in the render, in the order of their times, each with its
 * frame, up to `capacity`, and returns how many. More than `capacity` holds
 * come out at frame 0 of the next. A message whose time had passed comes out
 * at frame 0, and is counted late. No allocation, no lock.
 * idle: the host says it has stopped rendering the outlet, until it next
 * does (WHILE IT IS IDLE). Any thread, the audio thread too. No lock.
 * counts: the messages that came out late, the ones lost because the outlet
 * held too many (1024 not yet rendered), and the ones it missed while it was
 * idle, since it joined. Any thread.
 * watch, seen: for a window that shows what is being sent. A watched outlet
 * is told of every channel message copied from the engines of its group, on
 * any channel. seen copies out the ones whose time its renders have reached
 * since it was last asked, in the order of their times, up to `capacity`,
 * and returns how many (their `frame` is 0). Of more than 2048 waiting, the
 * oldest are forgotten. Not the audio thread's.
 *
 * WHAT IS COPIED
 * A host hands an outlet nothing. An engine attached with a clock group
 * copies to the outlets of the group each channel message a client sends it
 * for its host's MIDI output port (clockwork_embed_midi_ports) or for every
 * port, as the client sends it:
 *   "/clockwork/schedule <time> <a /clockwork/midi/out/ send>", for that
 *   time, which the client sends before it;
 *   a /clockwork/midi/out/ send as it stands, for its own trailing timetag,
 *   or with none for now: the first frame of the outlet's next render.
 * A send for every channel is copied to each. A flush of what the engine
 * holds for its clients ("/clockwork/sched/flush" of "default", or of no
 * tag) discards the copies that have not yet come out, and so does the
 * engine's close. The copies an outlet lost are counted for the engine too
 * (ClockworkEmbedMidiStats, outlet_dropped). An engine refuses a send whose
 * own timetag is for later than the block it meets it in; an outlet holds
 * its copy to that time.
 *
 * WHILE IT IS IDLE
 * A host may stop rendering an outlet and go on rendering the engines of its
 * group, and need not say so. An outlet is idle from when its host says so,
 * or from when the group's clock is a second past its last render, until its
 * next. It is sent no copies, and nor is its window: the ones on its channels
 * are counted missed, for it and for the engine. The render that ends it sends
 * a note off at frame 0 for each note the outlet had sent on and not off, and
 * lets go of what it still held that is due, which is counted missed too.
 * What it held for later comes out at its time.
 * A note whose note off an outlet missed, or lost because it held too many,
 * does not sound on: the outlet sends a note off for it once it has rendered
 * the time of the one it did not get. */
typedef struct ClockworkMidiOutlet ClockworkMidiOutlet;
typedef struct ClockworkMidiOutletCounts {
    uint64_t late;
    uint64_t dropped;
    uint64_t missed;
} ClockworkMidiOutletCounts;
ClockworkMidiOutlet* clockwork_midi_outlet_join(uint64_t clock_group, double sample_rate, double origin_ntp,
                                                ClockworkStatus* status);
ClockworkStatus clockwork_midi_outlet_rate(ClockworkMidiOutlet* outlet, double sample_rate);
void     clockwork_midi_outlet_leave(ClockworkMidiOutlet* outlet);
void     clockwork_midi_outlet_set_channels(ClockworkMidiOutlet* outlet, uint16_t channels);
uint16_t clockwork_midi_outlet_channels(const ClockworkMidiOutlet* outlet);
void     clockwork_midi_outlet_idle(ClockworkMidiOutlet* outlet);
uint32_t clockwork_midi_outlet_render(ClockworkMidiOutlet* outlet, double stamp_seconds, uint32_t frames,
                                      ClockworkEmbedMidi* events, uint32_t capacity);
ClockworkMidiOutletCounts clockwork_midi_outlet_counts(const ClockworkMidiOutlet* outlet);
void     clockwork_midi_outlet_watch(ClockworkMidiOutlet* outlet, int watched);
uint32_t clockwork_midi_outlet_seen(ClockworkMidiOutlet* outlet, ClockworkEmbedMidi* seen, uint32_t capacity);

/* ONE pass of an attached engine's control side, on the calling thread, for a
 * host that runs it (CLOCKWORK_EMBED_HOST_CONTROL): every verb the audio
 * thread has handed over since the last pass, answered. One thread at a time,
 * never the one that renders, and not while clockwork_embed_reconfigure or
 * clockwork_embed_close runs. Never blocks: a pass with nothing to do returns
 * at once. 1 when a pass ran; 0 when there is none to run: a booted handle
 * (its engine runs its own), an engine with no control side, or one whose
 * own thread runs the pass. */
uint32_t clockwork_embed_control_pass(ClockworkEmbed* h);

/* Returns why the engine stopped, or NULL while it runs. A sandboxed engine
 * (src/sandbox) stops when its module traps: an out-of-bounds memory access,
 * a call stack overflow or an abort inside the core or the guest. From then
 * on clockwork_embed_render() outputs silence and clockwork_client_send()
 * returns CLOCKWORK_E_NO_INSTANCE. To recover, close the handle and attach a
 * new engine. Always NULL for a native engine. Any thread. */
const char* clockwork_embed_fault(const ClockworkEmbed* h);

/* For tests: makes a sandboxed engine trap during its next block, as a
 * memory bug in the core or the guest could. Does nothing for a native
 * engine. Any thread. */
void clockwork_embed_test_trap(ClockworkEmbed* h);

/* Release: a booted engine closes its device and shuts down; an attached
 * one detaches. The client is closed with it. */
void clockwork_embed_close(ClockworkEmbed* h);

#ifdef __cplusplus
}
#endif
