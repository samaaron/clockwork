<!-- SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial -->
<!-- Copyright (c) 2025-2026 Sam Aaron -->
# Command transports

How OSC commands reach clockwork, and how replies get back.

**One at a time.** An engine has one transport, installed by its host
(`ClockworkEngine::setTransport`). The flags below are SuperSonic's host's
(`host/EngineHost.cpp` in that repository), which takes exactly one of them
and refuses to start with none, or with more than one:

```
pick exactly one of --tcp / --uds / --pipe / --shm-commands
```

The cue server and outbound OSC are unaffected, and that host's `-u` still
numbers the shared-memory segment.

| flag | transport | shape |
|---|---|---|
| `--tcp <port>` | TCP, length-prefixed OSC (respects `-B`) | stream, network |
| `--uds <path>` | Unix socket, file mode 0600 | stream, local |
| `--pipe <name>` | Named pipe, owner-only DACL, no remote clients | stream, local |
| `--shm-commands` | the segment's peer command plane | ring, local |

There is no datagram command port. UDP and the Unix datagram socket were
removed because a datagram cannot carry the secret once per connection: every
datagram would have to carry it, and one captured datagram would give it
away. A client that spoke to scsynth over UDP does not reach clockwork.

**The stream transports ask for a secret.** TCP, the Unix stream socket and
the named pipe start only with the host's per-boot secret: 32 random bytes
that whoever launches the host gets to it by a path other processes cannot
read, never the command line or the environment; where the host reads them
is the host's decision (`clockwork_comms_secret_from_bytes`). A client's first
frame on a connection must be `/clockwork/auth` with the 32 bytes as a blob.
Nothing is delivered before it, and a connection that sends anything else
first, or nothing within 2 s, is closed and counted. The secret crosses TCP in
the clear, so TCP binds loopback unless `-B` names an address, and the log
says so once when it binds anything else.

The local transports are owner-only by file mode or DACL as well. `--uds` is
macOS and Linux; `--pipe` is Windows. They are the same idea — local IPC
addressed by a path rather than an IP — on the two platform families.

The socket file is created `0600`. There is a bind-then-chmod window, so put
the socket in a `0700` directory rather than relying on the mode alone. The
named pipe is built with an SDDL DACL admitting only SYSTEM and the current
user's SID, and rejects remote clients.

**One client.** A stream server accepts one connection that presented the
secret and one still presenting it; anything more is closed at accept, and
nothing displaces a connection, so an unauthenticated connection occupies the
server for 2 s at most and never the client's place. How many things stand
behind the one client is the host's. TCP, the UDS stream socket and the named
pipe share `StreamOscTransport`: an accept loop, that admission, and
length-prefixed framing to find message boundaries.

## The transports are a client library, not the engine's

An engine has no sockets. It has one reply door, `IOscTransport`, and the
in-process `CallbackTransport` behind it by default. The NIF puts its own
there, `NifTransport` (`src/nif/clockwork_nif.cpp`), which hands each reply to
the registered Erlang processes. The transports described in this file live in
`src/comms/` (`clockwork_comms.h`, CMake target `clockwork_comms`, Rust crate
`clockwork-comms`) and are linked by a HOST that wants a wire: SuperSonic's
own main (its `host/`), a GUI that embeds the engine and opens
a port for its language server. Which connection the client is lives there
too, on the client's side of the door, because "who is on the other end" was
never the engine's question. What the client asked to be told is the core's
to keep (`clockwork_client_wants`, `lanes.h`), the same on every host.

That is the same arrangement as the web, where the JavaScript client owns the
wire and the worklet knows nothing of it. A host that embeds clockwork in its
own process needs none of this: it calls the client API directly and the lane
is plain memory.

The Rust half of the library is carried in the native umbrella under the
`comms` cargo feature, so a host linking `clockwork_comms` finds the symbols;
an engine-only build leaves the feature off and has no socket transport at
all. What stays in the engine is what the ENGINE needs a socket for: the cue
server and outbound OSC, in `clockwork-osc-net`.

## Transports start after init

Every transport starts *after* `clockwork_init`, because the ingress ring has
to exist before a packet can be written to it.

## --shm-commands

Not a socket: a command ring in the engine's shared-memory COMMAND segment
(docs/SEGMENTS.md), for one trusted co-located peer. It needs `-u > 0` — not
to bind anything, but because a non-zero port is what makes the engine
create its segments — and the command segment exists only with this flag.
The peer reaches it through the attach endpoint below, as a peer; one holds
it at a time.

It is also the one transport with no receive wiring in the host: the engine's
control pass drains the plane's command ring — on the engine's gateway thread,
or the host's own when the host drives control — rather than a recv thread
calling in.

## The shared-memory attach endpoint

The engine has two segments (docs/SEGMENTS.md): the PUBLISHED one — the
arena: clock, metrics, scopes, taps, the node tree — which any number of
readers map read-only, and, with `--shm-commands`, the COMMAND one — the
peer plane and the bulk lanes — which one peer maps read-write. Neither has
a name. The engine creates them anonymously (`memfd` on Linux, an unlinked
POSIX object on macOS, an unnamed file mapping on Windows), so nothing can
open them by guessing, nothing another user can plant stands in their way,
and nothing is left behind when the engine dies — the pages go with the
last mapping. A client is *given* a segment instead: it connects to the
attach endpoint and receives a duplicate of the engine's handle, as
`SCM_RIGHTS` ancillary data over a Unix socket, or, on Windows, duplicated
straight into the client process over a named pipe (`shm_attach.hpp`). A
reader's duplicate is a READ-ONLY handle: the kernel refuses it a writable
mapping.

That is a separate endpoint from the command transport because only a local
socket or pipe can carry an OS handle. A host that talks TCP to its engine
(Sonic Pi's daemon does, so the same code path serves every platform) still
needs its GUI to reach the segment, and the GUI is not the process that
connected.

`--shm-endpoint <path|pipe>` names it. Unset, it is derived from the port:
`$XDG_RUNTIME_DIR/clockwork-shm-<port>.sock`, else `$TMPDIR/…`, else a
uid-tagged path under `/tmp`; on Windows `\\.\pipe\clockwork-shm-<port>`. Attaching
asks for the per-boot secret: a client's first frame on the endpoint is the
same auth frame the stream transports take, then a 4-byte role word (1 a
reader, 2 a peer). A client that sends anything else, or nothing within 2 s,
gets no hand-off and is counted. A peer where there is no command segment,
or while another peer holds it, gets a hello that says so and no segment;
a peer that is served keeps its connection open as the lease, and closing
it (or dying) releases the segment. Both sides also check the peer's uid
(owner-only DACL on Windows), so a client that only knows the port still
meets its own engine and nobody else's. The C client API does the whole
hand-off: `clockwork_client_open_shm(endpoint, secret)` for a reader,
`clockwork_client_open_shm_peer(endpoint, secret)` for the peer, with
`clockwork_client_default_endpoint(port)` for the derived name.

## Tokens

Every message has a slot beside it for a number, a **token**, on the way in
and on the way out. Zero means none.

On the way in the sender sets it. Clockwork carries it in the frame's ring
`Message` header and hands it to the DSP with the message (`dsp_osc`). On the
way out whoever writes a message sets it: a DSP puts what it chooses there
(`emit_osc`), and Clockwork puts the token of the message it is answering on
its own answers and refusals, and zero on a notification. Whatever is in the
slot is handed to the client with the message. Clockwork never acts on it.

So a sender gets its token back on a DSP's answer only where the DSP passes
it on.

The token is a **label, not an address**. An engine has one client and
everything on the egress is handed to it: `IOscTransport` is one call,
`deliver(data, size, token, ntp)`. The token lets that client match an answer to
the message it answers, and decides nothing about where the answer goes.

Where a sender sets it:

* an in-process client passes it to `clockwork_client_send`, and a host to
  `ClockworkEngine::ingest`;
* the shm peer passes it to `clockwork_client_send` too: it rides in the
  command ring's frame, and an outgoing message's token rides in the reply
  ring's;
* a web channel writes its own id on every message it sends;
* the stream transports carry OSC bytes alone, so a message from a socket
  arrives with no token and an answer leaves without one. A host that wants
  its remote client to use tokens carries them in its own framing;
* the NIF sends every message with one fixed number.

Where the client reads an outgoing message's token:

* `clockwork_client_poll` gives each message's token in
  `ClockworkClientMessage::token`;
* a transport is given it by `deliver`, and `ClockworkEngine::onReply` after
  it.

Clockwork's own answers carry the token of the message they answer, a refusal
included. A DSP's answers carry it when the DSP passes it back, which is the
DSP's choice (docs/BOUNDARY.md).

## A reply's time

The engine writes its time into the frame of every message it sends out: the
start of the block being rendered, for a message the audio thread wrote in a
block, and the start of the latest block for one written between blocks or
by the control thread. It is NTP 32.32, as a bundle's time tag is. OSC
replies have no time in them (scsynth's `/n_end` reports that a node ended,
not when), and a client reads a reply some blocks after it was written.

Where the client reads it:

* `clockwork_client_poll` gives it in `ClockworkClientMessage::ntp`, to a
  client in the engine's process and to the shm peer alike: the engine's
  gateway writes it into the peer's reply ring before the message;
* in a browser, an `'in:osc'` event's `timestamp` is that time, in seconds;
* a transport is given it by `deliver`. The stream transports and the NIF
  send the OSC alone, so a client on a socket and a NIF subscriber do not get
  it, and `ClockworkEngine::onReply` is not given it.

The number of time bytes in a frame is published where the ring is: the
arena's table for the engine's two out rings
(`CLOCKWORK_GEOM_RING_TIME_BYTES`), and `rep_time_bytes` in the plane header
for the peer's reply ring. A reader that takes off another number refuses to
attach.
