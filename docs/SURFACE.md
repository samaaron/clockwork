<!-- SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial -->
<!-- Copyright (c) 2025-2026 Sam Aaron -->
# Two kinds of verb

Clockwork answers about two hundred OSC addresses under `/clockwork/`. They are
not one surface. They divide by **who is in charge**, and a guest that is in
charge of itself needs only half of them.

## Transport — every guest needs this

Clockwork owns the devices. Nothing in a guest can enumerate a MIDI port,
open a socket, or notice a device being unplugged, because the guest is behind
`dsp_api.h` and has no operating system under it. So this half cannot move:

    midi/ports, midi/ports/get, midi/ports/list, midi/ports.reply
    midi/in/enable, midi/out/enable
    midi/notify/subscribe, midi/notify/unsubscribe
    midi/in/*                     inbound events, as they arrive
    midi/clock/sync, midi/clock/tick
    midi/clock/follow, midi/clock/unfollow, midi/clock/followers
                                  a port clocked continuously from a timeline
    osc/cue-server/*, osc/notify/*
    devices/*, drivers/*, clock/*, notify, debug, statechange
    render                        render N frames when Config::manualAudioPump
                                  is set (below)
    param/define, param/list, param/set,    the parameter table (docs/PARAMS.md)
    param/text
    audio/source                  whether audio is being rendered, and by what (below)

Plus the part with no OSC address at all: `clockwork_sink_send(sink, bytes, when)`,
which is how a guest gets bytes onto a wire with a time attached. That is the
whole of what a self-directed guest needs from this side.

## Client verbs — only a guest that is not doing it itself

    midi/out/note_on, note_off, control_change, pitch_bend, program_change,
             channel_pressure, poly_pressure, raw, sysex,
             clock, start, stop, continue
    midi/clock/beat
    osc/send
    schedule, sched/flush

Every one of these exists because something OUTSIDE clockwork is driving it
event by event. They are conveniences for a client that speaks OSC to
clockwork directly, and they are the shape of a language runtime driving clockwork.

## Why the line is there

Engines sit on opposite sides of it.

**clockwork.** The client is in charge. It sends `/clockwork/midi/out/
note_on` and `/clockwork/schedule`, and clockwork holds and emits on its
behalf. Both halves are needed.

**A self-directed engine.** The VM is in charge. It holds its own schedule, and every MIDI
and OSC message it sends is one it decided to send — reaching a wire through
`clockwork_sink_send` with its own `when`, never through ingress. The client half is
not merely unused there; it is a second way to do something the VM is already
doing, with worse timing, because a message that goes out through ingress and
clockwork's queue arrives at the device later than one handed straight to the
platform with a timestamp on it.

This is the same split `CLOCKWORK_SCHEDULER` already makes for the timed
store, for the same reason and along the same boundary. `holds_schedule` in
`dsp_api.h` is the DSP declaring which side it is on.

## The option

The client half is compilable out, as the timed store already is:
`CLOCKWORK_CLIENT_VERBS=OFF` builds none of `midi/out/*` (`midi/out/enable`
is the transport's and stays), `midi/clock/beat` or `osc/send`, so a
VM-shaped build does not carry a surface it will never answer. `schedule` and
`sched/flush` follow `CLOCKWORK_SCHEDULER`, the same split made earlier along
the same line.

A client that sends one of them to such a build is refused BY NAME —
`/clockwork/error <address> "client verb: this build has none
(CLOCKWORK_CLIENT_VERBS=OFF)"` — rather than the verb falling through as
unknown, which would say the verb was never real instead of that this build
dropped it. The list is one function, `clockwork_sys_is_client_verb()` in
`src/clockwork_sys.h`, so a reader can see which verbs went rather than
inferring it.

The transport half stays in every build, because owning a device is the one
thing a guest cannot do for itself. That is, in the end, what clockwork is
for: it owns the hardware and the clock, and it hands both to whatever is in
charge.

## Inbound events

What a MIDI port or a game controller sent — `midi/in/*`, `gamepad/in/*`,
and the `midi/ports` / `gamepad/devices` pushes — is one thing wherever it
came from. A native subsystem's callback writes it into the IN ring; on the
web the client's front writes it there from the main thread, carrying the
moment it arrived as a trailing timetag. From there ONE route on the audio
thread (`clockwork_event_route`) sends it out over the egress to the clients
subscribed to that subsystem, and hands it to the guest if the guest asked
(`DspInfo::wants_events`) — the one thing under the prefix that reaches a
DSP, and only because it asked. A client subscribes the same way on both
hosts; a guest that sets the flag never learns which host it is on.

A game controller's events are made in one place for every host
(`rust/clockwork-gamepad`, `pads.rs`), so a client keeps no state of its own
to read them. A button's event says what it is: its `edge` is 1 for a press,
-1 for a release and 0 for a change of value in a button that stays as it
was. A controller that leaves lets go of everything it held, as events,
before the devices say it has gone. And a client that asks to be told
(`gamepad/notify/subscribe`) is answered with the devices there are now
every time it asks, on every host, by the one rule that says what each
gamepad verb does (`Registry::answer`, `io.rs`).

## Rendering on request

An engine normally renders continuously, from an audio device, or from a
timer when it is headless. With `Config::manualAudioPump` it renders a block
only when asked: a host in the same process calls `pumpAudioBlock()`, and a
client over a transport sends `/clockwork/render`. With
`Config::freewheelClock` the clock counts rendered frames instead of reading
the wall clock. With both set, the same commands give the same audio on every
run, whatever the machine's load. Tests that check a guest's audio need that.

    /clockwork/render <frames:i> [token:i]
    → /clockwork/render.reply <frames rendered:i> [token:i]

The engine renders at least `frames`, in whole blocks, and replies when it has.
Before each block it waits for the control pass to finish delivering what
clients sent and what the previous block produced, then calls
`Config::beforeRenderedBlock` so the host can finish work audio depends on
(SuperSonic runs its file loads there). So every command sent before a render
is applied from that render's first block. For identical audio on every run,
a client waits for the reply before sending more commands: a command sent
during a render is applied in whichever block is rendered next.

If the control pass is still busy after 30 s (a stuck engine), the engine
stops rendering and replies with the number of frames it rendered, fewer than
asked. An engine that renders from a device or a timer refuses the verb.

## Whose thread

Both halves are answered off the audio thread by one control pass: the
control-ring drain, the peer command plane, the MIDI clock producer, the
egress drain. Whose thread runs it is the host's choice. By default the
engine's own gateway thread runs it after every audio block and whenever a
ring it drains is written, and sleeps otherwise; a host that owns the
process sets `Config::hostDrivesControl` and calls
`ClockworkEngine::controlPass()` from a thread of its own, and the engine
starts no thread for it — the same way `Config::hostDrainsEgress` makes the
host the consumer of the egress rings.

An engine its host ticks (`clockwork_embed_attach`) answers on the audio
thread, inside the render: the clock, what a client asks to be told, a
host's MIDI. It has no control pass unless it asks for a subsystem that needs
one, which game controllers do (`CLOCKWORK_EMBED_GAMEPAD`). Then it has the
same pass, draining the same control ring by the same drain
(`native/ControlRing.h`), with one difference: it does not SERVE the ring.
Its client's verbs all ride the in ring, in order with one another, and the
audio thread puts on the control ring the ones the pass has a handler for
(`embed/EmbedControl.h`); every other verb is answered or refused in the
render, as it is with no pass. The engine starts a thread for the pass at
attach, or the host runs it (`CLOCKWORK_EMBED_HOST_CONTROL`,
`clockwork_embed_control_pass`), as a booted engine's host may.

On the web there is no pass to run: the worklet has no NRT thread, and no
device to answer a MIDI or gamepad verb with — Web MIDI and the Gamepad API
exist on the main thread only. So the audio thread FORWARDS every verb it
does not answer itself (ping, echo, the clock snapshot, `sched/flush`, the
asset hand-off, the parameter table) back out over the egress to the client
that sent it, wrapped in a bundle whose timetag is the call's time: 1 for a
verb that never waited,
the scheduled moment for one the scheduler fired
(`clockwork_host_forward_route`, `clockwork_host_forward` in `lanes.h`). The
client's front (`js/lib/host_front.js`) is the far end: it answers
`midi/` and `gamepad/` through the managers (a gamepad verb by handing it
to the same Rust a native engine answers it with), hands a timed send to the
browser with its moment as the timestamp, and refuses anything else under
the prefix by name — the same shape as the native gateway's far end, on the
one thread the web has for it.

A guest that is in charge of itself never sends a verb: it opens a sink and
sends with its own `when` (`clockwork_event_sink.h`). On the web the host is
that sink's endpoint too — installed by the same switch — so a guest's send
goes out the same way, `/clockwork/midi/sink/send <port> <bytes>` inside a
bundle carrying its time, and the front hands the browser the bytes with the
moment. The port is opened on demand, as opening a sink onto a port opens it
natively. Nothing about the guest changes between the two hosts: it said
when it meant, and the edge did the rest.

## Audio source

The guest runs only while blocks are being rendered: a client's command is
applied at the start of a block, and the guest's replies are sent from a
block. So a client needs to know whether blocks are being rendered. A reply
timeout should not count while nothing is rendering, and the client can tell
the user that nothing will play until they connect a device. Clients that
have registered with `/clockwork/notify` receive:

    /clockwork/audio/source <source:s>

`source` is one of:

- `device`: an audio device is rendering the blocks.
- `timer`: the engine is headless (`Config::headless`), and a timer renders
  the blocks at the device's rate.
- `requests`: blocks are rendered only when asked for
  (`Config::manualAudioPump`), by a host in the same process or by a client
  with `/clockwork/render`.
- `none`: no device could be opened, so nothing is rendering. The engine
  keeps looking for a device and starts playing when one appears. Anything
  scheduled in the meantime then plays late, by the time it waited.

The engine sends it as the last message of the snapshot a client gets when
it registers, after the `statechange`. After that it sends it each time the
source changes, once the change has finished. A switch between two devices
is `none` for a moment, and no message is sent for that: clients receive
`none` only when the engine is left with no device.

On the web the page's `AudioContext` takes the place of the device. The JS
client reports the same values with `getAudioSource()` and the
`audio:source` event (`{ source, previous }`): `device` while the
`AudioContext` is running; `none` while it is suspended or interrupted (the
browser has not let it start yet, or a call or another app has taken the
audio), and when there is no `AudioContext`; and `requests` for an
`OfflineAudioContext`, which renders only when `startRendering()` is called.
The fix differs (a tap on the page on the web, connecting a device on
native), but a host can decide to show "no audio" from the same value on
every target.

## Device verbs

`devices/*`, `drivers/*` and `inputs/enable` exist where clockwork owns the
audio device: the native device layer. On the web the page owns the output,
and the client's front refuses them; an attached engine's host owns it, and
the engine refuses them, or forwards them to a host that asked for that.

The ones that change the device — `devices/switch`, `devices/mode`,
`devices/reopen`, `drivers/switch`, `inputs/enable` — do their work on the
engine's device lane, not on the control pass: a device change can take
seconds, and the pass goes on answering meanwhile. The ones that ask
about it — `devices/list`, `devices/current`, `devices/report`,
`drivers/list` — are answered there too, so an answer describes the device
any change in flight leaves behind, and the pass never waits for one.

`devices/switch <output> <rate> <buffer> [<input>]` is acknowledged at once
with `devices/switch.reply 1` — heard, nothing more — and ends in exactly one
`devices/switch.done`, sent to a client that has asked for the engine's
lifecycle (`/clockwork/notify`):

    success, requestedOutput, requestedInput, actualOutput, actualInput,
    error, inputUnavailable, inputUnavailableReason, sampleRate, bufferSize

`actualOutput` is where the engine is when it is over, whether or not the
switch succeeded; a client records its user's choice from this, and only
from this. `sampleRate` and `bufferSize` are likewise what the engine is at,
not what was asked for: a device held at another rate by another program
refuses the one asked for, and a client that saved its own request would ask
again at every launch. The output `__system__`, or the device table's default-follow row
by name, means "follow the system default" — and following it is not
choosing it: nothing is pinned, so the engine follows the next move too.
On a driver with no default (ASIO) it moves to a driver with one: the one it
booted on when that has a default, otherwise the first that does.
Turning inputs off (input `__none__`, or `inputs/enable 0`) leaves the output
mode alone. One gap, known: a named output and `__none__` in the same switch
turns the inputs off and does not switch the output.
