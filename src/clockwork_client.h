/* SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
 * Copyright (c) 2026 Sam Aaron
 *
 * clockwork_client.h — the contract between clockwork and a client.
 *
 * dsp_api.h is the other side of the engine: what a guest implements. This is
 * what a CLIENT gets — anything that drives clockwork from outside the audio
 * thread. A GUI, a language binding, a test harness, a CLI, a browser tab
 * calling this compiled to WebAssembly. They differ in language and in where
 * they run; they do not differ in what they need, which is why this is one
 * header rather than one per consumer.
 *
 * Everything a client does is here: put a message in, take messages out, and
 * look at the regions the engine publishes. Nothing above that — no notion of
 * a synth, a node, a sample or a track. Those belong to whatever guest is
 * loaded, and a client that knows about them knows it on its own account.
 *
 *
 * ── ONE CLIENT ──────────────────────────────────────────────────────────────
 *
 * An engine has one client: one program, however many threads and handles it
 * opens. Its threads and the engine's own transports share the ingress ring
 * and its write lock, and a lock with no owner is sound only because they
 * share a fate. A client that dies mid-send stops the ring for the life of the
 * process, and that ends the session. This is the design, not a gap.
 *
 * Several programs sharing one engine — each surviving the others' crashes,
 * each with its own view of the session — is application behaviour, and it
 * belongs in the application: one program is the client and serves the rest
 * however that app needs. It is not Clockwork's.
 *
 *
 * ── ONE IMPLEMENTATION ──────────────────────────────────────────────────────
 *
 * The ring arithmetic — the sequence numbers, the wrap, the padding marker,
 * the alignment, the read head against a producer that never blocks — is a
 * page of subtle code, and a mistake in it does not fail cleanly: it yields a
 * torn message, or a reader that stalls, at a moment nobody can reproduce. It
 * is written once, here, and every consumer uses it.
 *
 * With one exception, made on purpose (docs/THREADS.md). In a browser, a
 * thread other than the audio worklet cannot run this code without a stack
 * inside the engine's memory, so it reaches the rings through js/lib/ring.js
 * instead: the same arithmetic in JavaScript. That copy is held to this one
 * by test/ring_wire.test.mjs, which replays the ring corpus, and by
 * test/ring_cross.test.mjs, which runs the two against each other on a booted
 * engine's rings.
 *
 *
 * ── TRANSPORTS ──────────────────────────────────────────────────────────────
 *
 * A client reaches an engine one of several ways, and the handle is the same
 * afterwards. Shared memory is the first, not the definition:
 *
 *   open_shm      another process on this machine, through the POSIX segment
 *   open_memory   the same address space — a plugin's GUI, or a WebAssembly
 *                 build where "the segment" is the wasm heap
 *
 * A socket transport belongs here too and is not written yet. When it is, it
 * adds an open_* and changes nothing else: a caller that holds a handle does
 * not know which one it opened, and regions it cannot reach report absent
 * rather than failing the call.
 *
 * THE ENGINE'S OWN TRANSPORTS ARE CLIENTS OF THIS, and that is the point of
 * putting it here rather than in a helper library beside the GUI. A message
 * from a client on a socket does not enter the engine by a private door: the
 * receiving thread mints an token for the sender and
 * calls clockwork_client_send with it, exactly as an in-process GUI does. One
 * ingress path, one implementation of the ring arithmetic, and a bug in it is
 * a bug everywhere rather than a bug in whichever copy was written last.
 *
 *
 * ── THREADS ─────────────────────────────────────────────────────────────────
 *
 * Every call here is for a CLIENT thread. None of it is real-time safe and
 * none of it belongs on an audio thread — a client does not have one, and the
 * engine's own is on the other side of the boundary.
 *
 * One handle is for one thread. Two threads of the client that both want to
 * talk to the engine open two handles; that is cheap and it is what the
 * ingress ring's multi-producer lock is for. The exception is deliberate and stated at
 * clockwork_client_poll: draining is single-consumer, so exactly one thread
 * may poll a given handle's egress. And one call is any thread's:
 * clockwork_client_wait, so a thread can sleep until there is something to
 * poll while another thread polls.
 *
 *
 * ── MEMORY ──────────────────────────────────────────────────────────────────
 *
 * This library allocates on open and frees on close, and not otherwise. Poll
 * fills an array the caller owns; regions hand back pointers into the mapping
 * rather than copies. A client that wants copies makes them, knowing what it
 * is paying — the header will not decide that for it.
 */
#ifndef CLOCKWORK_CLIENT_H
#define CLOCKWORK_CLIENT_H

#include <stddef.h>
#include <stdint.h>

typedef struct ClockworkCore ClockworkCore;   /* clockwork_core.h */

#ifdef __cplusplus
extern "C" {
#endif

/* ── Versioning ──────────────────────────────────────────────────────────────
 *
 * The number this header describes. clockwork_client_abi_version() returns
 * what the library was built as, so a binding loaded against a different
 * library can refuse rather than misread a struct.
 *
 * Structs here grow by APPENDING, never by reordering, and every one that may
 * grow carries its own `struct_bytes` as its first field: a caller sets it to
 * sizeof(its version), and the library fills what fits and leaves the rest.
 * That is what lets a new library serve an old client and the reverse.
 */
#define CLOCKWORK_CLIENT_ABI_VERSION 1u

uint32_t clockwork_client_abi_version(void);

/* ── Status ──────────────────────────────────────────────────────────────────
 *
 * Every call that can fail says why. There is no errno, no last-error, and no
 * status hidden on the handle: a thread's failure is returned to that thread.
 */
typedef enum ClockworkStatus {
    CLOCKWORK_OK = 0,

    CLOCKWORK_E_ARG,        /* a null pointer, a zero length, a bad enum */
    CLOCKWORK_E_VERSION,    /* the engine's layout is not one this build reads */
    CLOCKWORK_E_NOT_FOUND,  /* no engine at that address/key */
    CLOCKWORK_E_PERM,       /* found, but not ours to open */
    CLOCKWORK_E_ABSENT,     /* the engine has no such region (see the note on
                             * regions: absent is an answer, not a fault) */
    CLOCKWORK_E_FULL,       /* the ingress ring had no room; try again later */
    CLOCKWORK_E_TOO_BIG,    /* the message cannot fit in the ring at any moment */
    CLOCKWORK_E_CLOSED,     /* the engine went away under us */
    CLOCKWORK_E_NOMEM,
    CLOCKWORK_E_NO_INSTANCE, /* the engine has no guest instance to take this:
                             * it is between instances (a cold restart) or its
                             * build failed. The message was not written. A
                             * message under /clockwork/ is never refused for
                             * this. Wait for /clockwork/setup, then send again
                             * (docs/RESTARTS.md). */
    CLOCKWORK_E_BUSY,       /* another peer holds the engine's command plane;
                             * try again once it has let go (docs/SEGMENTS.md) */
    CLOCKWORK_E_TIMEOUT     /* a wait's time passed with nothing new: an
                             * answer, not a fault (clockwork_client_wait) */
} ClockworkStatus;

/* A phrase for a status, for logs and for bindings that want to raise. Static
 * storage, never null, never allocated. */
const char* clockwork_client_status_text(ClockworkStatus s);

/* ── The handle ──────────────────────────────────────────────────────────── */

typedef struct ClockworkClient ClockworkClient;

/* Attach to an engine in another process on this machine, as a READER.
 *
 * `endpoint` is the engine's attach endpoint: the Unix socket (macOS/Linux) or
 * named pipe (Windows) it serves its segments from — what it was started with
 * as --shm-endpoint, or clockwork_client_default_endpoint(port) when it was
 * not. A segment has no name; the engine hands over a duplicate of its handle
 * on connect, and only to a client running as the same user. An engine
 * started with -u 0 has no segment and no endpoint; that, an engine that is
 * not there, and one whose layout this build does not recognise are all
 * CLOCKWORK_E_NOT_FOUND. `secret` is the engine's per-boot secret, 32 bytes
 * (clockwork_comms_secret.h): the endpoint hands a segment only to a client
 * that presents it. Null is CLOCKWORK_E_ARG; refused is CLOCKWORK_E_PERM.
 *
 * A reader has the PUBLISHED segment, read-only (docs/SEGMENTS.md): the
 * metrics, the clock, the taps, the scope, the window — everything the engine
 * writes for others to see. It cannot send, take replies or reach the bulk
 * lanes: those calls return CLOCKWORK_E_PERM. */
ClockworkClient* clockwork_client_open_shm(const char* endpoint, const uint8_t* secret,
                                           ClockworkStatus* out_status);

/* Attach as the PEER: a reader's view AND the engine's command plane — the
 * command ring clockwork_client_send writes, the reply ring
 * clockwork_client_poll takes from, and the bulk lanes. One peer at a time:
 * while another holds the plane this is CLOCKWORK_E_BUSY, and an engine whose
 * host did not enable the plane (--shm-commands) is CLOCKWORK_E_ABSENT. The
 * hold lasts until clockwork_client_close, or until this process dies. */
ClockworkClient* clockwork_client_open_shm_peer(const char* endpoint, const uint8_t* secret,
                                                ClockworkStatus* out_status);

/* The peer, through handles already received: the published segment's, the
 * command segment's, and on Windows the event that wakes the engine's control
 * pass (0 elsewhere) — shm_attach::receive_command_plane, or duplicates within
 * the engine's process. All owned by the client from here, whether or not
 * the open succeeds. No lease is held: the caller's hand-off is the caller's
 * to account for. */
ClockworkClient* clockwork_client_open_shm_peer_handles(intptr_t reader_handle, intptr_t command_handle,
                                                        intptr_t wake_event, ClockworkStatus* out_status);

/* The endpoint an engine on `port` serves at unless told otherwise: under
 * XDG_RUNTIME_DIR or TMPDIR on POSIX, \\.\pipe\clockwork-shm-<port> on
 * Windows. Written NUL-terminated into `buf`; returns the length it needed,
 * so a result >= `cap` means the buffer was too small and nothing usable was
 * written. */
uint32_t clockwork_client_default_endpoint(uint32_t port, char* buf, uint32_t cap);

/* A reader through a handle already received — the published segment's
 * read-only descriptor, from a Unix socket or duplicated into this process —
 * for a host that does the hand-off itself. Owned by the client from here,
 * whether or not the open succeeds. */
ClockworkClient* clockwork_client_open_shm_handle(intptr_t native_handle,
                                                  ClockworkStatus* out_status);

/* Attach to an engine in THIS address space: a plugin whose GUI is in the same
 * process, or a WebAssembly build where the engine's arena is the wasm heap.
 *
 * `base` is the engine's arena base and `bytes` its length. Nothing is mapped
 * and nothing is owned — the caller guarantees the memory outlives the handle. */
ClockworkClient* clockwork_client_open_memory(void* base, uint32_t bytes,
                                              ClockworkStatus* out_status);

/* Release the handle. Safe on NULL. Regions handed out by this handle are
 * invalid afterwards. */
void clockwork_client_close(ClockworkClient* c);

/* ── What is on the other end ────────────────────────────────────────────────
 *
 * Filled by clockwork_client_info(). Grows by appending; set struct_bytes.
 */
typedef struct ClockworkClientInfo {
    uint32_t struct_bytes;      /* in: sizeof(ClockworkClientInfo) as you know it */

    uint32_t abi_version;       /* the library's, for a binding that wants to check */
    uint32_t engine_version;    /* which Clockwork: its commit's first 8 hex digits as a number (0: unknown), to show, not to check */
    uint32_t features;          /* CLOCKWORK_FEATURE_* — what this engine has */

    double   sample_rate;
    uint32_t block_frames;
    uint32_t input_channels;
    uint32_t output_channels;

    /* How many bytes the ring this handle sends into holds, and the largest single message it always takes, wherever
     * its write position is: half the ring, less a frame's 16-byte header, because frames never wrap round the end of
     * the ring. A larger message is refused as CLOCKWORK_E_TOO_BIG. A client sending a lot at once sizes its bursts by
     * send_ring_bytes. Both 0 for a reader, which cannot send. */
    uint32_t send_ring_bytes;
    uint32_t max_message_bytes;
} ClockworkClientInfo;

/* Feature bits. A client asks rather than assumes: an engine built for an
 * embedded target may have no taps, no scope and no bulk lanes, and a client
 * that renders a scope should grey the control rather than read zeros. */
#define CLOCKWORK_FEATURE_TAPS      (1u << 0u)
#define CLOCKWORK_FEATURE_SCOPE (1u << 1u)
#define CLOCKWORK_FEATURE_BULK       (1u << 2u)   /* assets + returns */
#define CLOCKWORK_FEATURE_WINDOW     (1u << 3u)   /* the guest publishes one */
#define CLOCKWORK_FEATURE_SCHEDULER  (1u << 4u)   /* timed messages are held */

ClockworkStatus clockwork_client_info(ClockworkClient* c, ClockworkClientInfo* out);

/* The engine's core, when the client was opened over memory a core in this
 * process holds (clockwork_client_open_memory, an embed handle's client):
 * what a host names in a log line of that engine's (clockwork_log), and what
 * the parameter table's calls take (params/clockwork_params.h). NULL
 * for a client of another process's engine, or of none. */
ClockworkCore* clockwork_client_core(const ClockworkClient* c);

/* ── Sending ─────────────────────────────────────────────────────────────────
 *
 * One OSC message or bundle, copied into the ring the engine reads: the
 * arena's ingress ring for an in-process handle, the command plane's ring for
 * the peer. A reader has no such ring and gets CLOCKWORK_E_PERM. Returns as
 * soon as it is queued: the engine reads it on its next block.
 *
 * `token` is a number of the client's own choosing, carried beside the
 * message to the guest. Clockwork's own answers to the message carry it, and
 * a guest's answers carry it where the guest passes it on, so a client with
 * several conversations in flight can tell them apart. Zero is legal and
 * means none. An answer reaches the client either way: there is one client,
 * and the token decides nothing.
 *
 * CLOCKWORK_E_FULL is a moment, not a verdict: the ring drains every block, so
 * a caller retries. CLOCKWORK_E_TOO_BIG is a verdict — the message is larger
 * than the ring always takes (max_message_bytes in clockwork_client_info: half
 * the ring, less a frame's header), and bulk belongs in the assets area
 * instead. A caller sending a lot at once sizes its bursts by send_ring_bytes.
 * A caller passing on someone else's message, one at a time for its asker,
 * answers that asker with clockwork_sys_refuse and CLOCKWORK_REFUSED_FULL or
 * CLOCKWORK_REFUSED_TOO_BIG (clockwork_sys.h) rather than dropping it with
 * nothing said. The engine's own ingest does not: a flooding sender's
 * refusals would crowd its answers out of the egress ring, so it counts the
 * drop in the metrics (messages_dropped) instead.
 */
ClockworkStatus clockwork_client_send(ClockworkClient* c,
                                      const uint8_t* osc, uint32_t bytes,
                                      uint32_t token);

/* ── Sending without a buffer of your own ────────────────────────────────────
 *
 * clockwork_client_send takes bytes that already exist somewhere. A caller
 * whose bytes DO NOT yet exist anywhere — an encoder that is about to build
 * the message — would otherwise have to build it into a buffer of its own and
 * have this copy it in. These three let it build the message in the ring, in
 * the place the message is going to live.
 *
 * That matters most where the two buffers are not even the same kind of
 * memory. A WebAssembly client's encoder writes to the JavaScript heap, which
 * the engine cannot address at all, so every message had to be copied into a
 * staging buffer inside the shared memory before it could be sent. Encoding
 * into the reservation removes both the staging buffer and the copy.
 *
 *     uint8_t* p = clockwork_client_send_begin(c, upper_bound, &st);
 *     if (p) {
 *         uint32_t n = encode_into(p, upper_bound);
 *         clockwork_client_send_commit(c, n, token);
 *     }
 *
 * BEGIN HOLDS THE RING'S WRITE LOCK UNTIL COMMIT OR ABORT. No other producer
 * can write while a reservation is open, so what happens in between must be
 * filling bytes and nothing else — no allocation, no callback into unknown
 * code, no early return. A caller that abandons a reservation stops that ring
 * for the life of the process. Bindings that can throw must commit or abort
 * from a finally.
 *
 * `max_bytes` is an UPPER BOUND, not a promise: commit says how much was
 * actually used and the ring advances by that. A generous bound is free
 * except at a wrap, where placement has to be decided before the true length
 * is known and the tail of the ring may go unused.
 *
 * Refusals are the same as send's, and on refusal no lock is held.
 */
uint8_t* clockwork_client_send_begin(ClockworkClient* c, uint32_t max_bytes,
                                     ClockworkStatus* out_status);

/* Publish `bytes` of the open reservation, which must not exceed the bound it
 * was opened with. On CLOCKWORK_E_ARG the reservation is released rather than
 * left open, so a caller that got the length wrong does not also wedge the
 * ring. */
ClockworkStatus clockwork_client_send_commit(ClockworkClient* c, uint32_t bytes,
                                             uint32_t token);

/* Give back an open reservation without publishing. Nothing a reader can see
 * was changed. Accepted with no reservation open, so an error path can call it
 * unconditionally. */
void clockwork_client_send_abort(ClockworkClient* c);

/* ── Receiving ───────────────────────────────────────────────────────────────
 *
 * One message off the engine's egress. The engine writes two rings — the
 * audio thread's replies, and the NRT gateway's replies and broadcasts —
 * and one poll takes from both; which ring a message rode is not the
 * client's concern. `bytes` points INTO the mapping and is valid until the
 * next poll on this handle — copy it if you need it longer.
 *
 * `ntp` is the engine's time when it wrote the message (NTP 32.32, as a
 * bundle's time tag is): the start of the block being rendered, for a
 * message the audio thread wrote in a block, and the start of the latest
 * block for one written between blocks or by the control thread. A peer in
 * another process gets the same time: the engine's gateway copies it to the
 * peer's reply ring with the message. A reply
 * has no time in it (scsynth's /n_end reports that a node ended, not
 * when), and a client reads it some blocks later, on another thread. The
 * engine writes this time into the message's frame as it writes the
 * message, so it is the same however late the message is read and whichever
 * client reads it.
 */
typedef struct ClockworkClientMessage {
    const uint8_t* bytes;
    uint32_t       length;
    uint32_t       token;   /* the token the request carried, or 0 */
    uint32_t       sequence; /* monotonic per ring; a gap means the ring lapped */
    uint64_t       ntp;      /* the engine's time when it wrote the message */
} ClockworkClientMessage;

/* Take up to `max` messages. Returns how many were written to `out`, which the
 * caller owns and sizes.
 *
 * THE BYTES ARE THE RING'S, AND THE CALLER'S UNTIL THE NEXT POLL. Nothing is
 * copied: each message points at its frame where it lies, so the space the
 * batch occupies is not given back to the engine when this returns but at the
 * start of the next poll. A writer that fills the ring in between is refused,
 * as any full ring refuses it, rather than let on to bytes still being read.
 *
 * WHICH RINGS: an in-process handle takes from the arena's two egress rings;
 * the peer takes from its command plane's reply ring, where every frame is a
 * reply or a notification for it (token the plane's token). A reader has no ring to take from and gets 0.
 *
 * SINGLE CONSUMER, AND THE RING HAS ONE. Polling TAKES: it advances the
 * egress ring's own read cursor, which lives in the engine's ring cursors and
 * is shared by every handle onto that engine. Two handles polling therefore
 * take from each other — whoever calls first gets the message and the other
 * never sees it, and a batch one handle still holds is given back by
 * whichever handle polls next. That is what a queue is, and it is what a
 * client draining replies wants: one handle.
 *
 * A second reader that wants to WATCH rather than take opens a tap instead;
 * see clockwork_client_tap_open below. Watching is the other shape, and it is
 * a different object precisely because it cannot be had by opening two of
 * these.
 *
 * A client that polls slower than the engine emits will see `sequence` jump.
 * That is the ring lapping, reported rather than hidden, because a client that
 * has missed a reply usually wants to know it missed one.
 */
uint32_t clockwork_client_poll(ClockworkClient* c,
                               ClockworkClientMessage* out, uint32_t max);

/* A client that delivers what it polls says what it could not deliver: `n`
 * destinations a message was meant for and did not reach — a peer gone, a
 * write refused, a full queue. Counted in the engine's metrics
 * (egressFramesUndelivered), as the engine's own gateway counts its own, so
 * whoever reads them sees every message that left the engine and reached no
 * one, whichever of the two delivered it. clockwork_route_egress (EgressRouter.h)
 * returns the number for a message it hands on. */
void clockwork_client_count_undelivered(ClockworkClient* c, uint32_t n);

/* ── Waiting ─────────────────────────────────────────────────────────────────
 *
 * A client with nothing to do sleeps until the engine says something, rather
 * than polling on a timer. The engine keeps a count of the times it has
 * spoken — once per audio block that wrote a reply, a notification or a debug
 * line, and once per message one of its own threads writes — and a wait
 * returns when the count is no longer the one the caller last saw.
 *
 * `seen` is the caller's: the count it last saw, 0 to begin with, and on
 * return the count now. CLOCKWORK_OK: the engine has said something since,
 * so poll. CLOCKWORK_E_TIMEOUT: `timeout_ms` passed first; 0 is a look, and
 * CLOCKWORK_WAIT_FOREVER has no deadline. The first wait returns at once if
 * the engine has said anything since it started, so a caller that waits
 * before it first polls misses nothing.
 *
 * OK IS A REASON TO POLL, NOT A PROMISE OF A MESSAGE: a wake (below), or a
 * poll that already took what was said, leaves nothing to take. A caller
 * polls, then waits again.
 *
 * ANY THREAD MAY WAIT, while another polls the same handle; nothing here
 * touches what poll keeps, and the count is the caller's rather than the
 * handle's for that reason. That is what a host needs whose screen runs on
 * a loop it does not own — a phone's main run loop, a window system's
 * event loop: it parks one thread here and has that thread tell the loop,
 * and a still screen costs nothing while the engine is quiet.
 *
 * A handle over an engine in this process waits on that engine: an
 * embedder's (clockwork_embed_client), or one opened with
 * clockwork_client_open_memory over the engine's arena. The peer's replies
 * come through a ring in another process that no word here yet covers, and
 * a browser's threads wait in JavaScript (js/lib/ring.js); both get
 * CLOCKWORK_E_ABSENT, as a build with one thread does, and as a handle over
 * memory no engine in this process holds does. A reader takes no replies
 * and gets CLOCKWORK_E_PERM.
 */
#define CLOCKWORK_WAIT_FOREVER 0xFFFFFFFFu

ClockworkStatus clockwork_client_wait(ClockworkClient* c, uint32_t* seen, uint32_t timeout_ms);

/* End every wait on this engine now, from any thread: each returns
 * CLOCKWORK_OK as if the engine had spoken, and polls nothing. For a host
 * stopping the thread it parked in clockwork_client_wait: it sets its own
 * stop, then wakes. */
void clockwork_client_wake(ClockworkClient* c);

/* ── Watching a ring ─────────────────────────────────────────────────────────
 *
 * A TAP reads a ring without taking from it. It carries its own cursor, so
 * several taps and the real consumer all see the same traffic, and none of
 * them shortens anyone else's view.
 *
 * That is what a logger, a traffic inspector or a protocol debugger wants: to
 * show what was sent without becoming part of why it arrived. It is also the
 * only way to see the INGRESS ring at all — the engine is that ring's
 * consumer, and a client that drained it would be eating the engine's input.
 *
 * A TAP CAN BE LAPPED, and that is not an error. Writers reserve space against
 * the real consumer's cursor and know nothing about observers, so a tap that
 * reads too slowly has its unread bytes overwritten underneath it. When that
 * happens the tap resynchronises to the newest data and counts what went past;
 * clockwork_client_tap_missed reports the running total. A caller that cares
 * polls more often or asks for more per call. A caller that does not care is
 * still correct: it simply sees recent traffic rather than all of it.
 *
 * Messages arrive exactly as clockwork_client_poll delivers them: `bytes` is
 * the OSC, and on the egress `ntp` is the engine's time, which the frame
 * carries before the OSC. So the two read alike and a caller can switch
 * between watching and taking without reshaping its code. A frame on the
 * ingress carries no time, and `ntp` is 0 there. `bytes` points into the ring
 * and is valid until the next call on this tap.
 *
 * One tap is for one thread, as one handle is.
 */
typedef struct ClockworkClientTap ClockworkClientTap;

/* How much storage a tap needs, for clockwork_client_tap_open_in: a caller
 * that keeps its taps in storage of its own rather than have this library
 * allocate one. Constant for a given build; ask rather than hard-code it. */
size_t clockwork_client_tap_sizeof(void);

/* Watch `ring`, which is CLOCKWORK_REGION_INGRESS or CLOCKWORK_REGION_EGRESS.
 * Watching starts at the ring's present head: a tap opened now shows what
 * happens next rather than replaying whatever the ring still holds.
 *
 * The tap borrows the client handle's mapping and must not outlive it. */
ClockworkClientTap* clockwork_client_tap_open(ClockworkClient* c, uint32_t ring,
                                              ClockworkStatus* out_status);

ClockworkClientTap* clockwork_client_tap_open_in(void* storage, size_t storage_bytes,
                                                 ClockworkClient* c, uint32_t ring,
                                                 ClockworkStatus* out_status);

void clockwork_client_tap_close(ClockworkClientTap* t);

uint32_t clockwork_client_tap_poll(ClockworkClientTap* t,
                                   ClockworkClientMessage* out, uint32_t max);

/* Frames written past this tap before it could read them, since it opened. */
uint64_t clockwork_client_tap_missed(const ClockworkClientTap* t);

/* ── Regions ─────────────────────────────────────────────────────────────────
 *
 * The engine publishes several spans of memory, and they are reached by NAME
 * rather than by one accessor each. A region added later is an enumerator, not
 * a new function, so a binding written today keeps compiling and links against
 * a newer library unchanged.
 *
 * ABSENT IS AN ANSWER. An engine with no guest window, or built without the
 * scope, returns CLOCKWORK_E_ABSENT — which a client renders as "nothing to
 * show" rather than treating as an error.
 */
typedef enum ClockworkRegionId {
    CLOCKWORK_REGION_METRICS = 1, /* engine counters; see clockwork_client_metrics */
    CLOCKWORK_REGION_WINDOW,      /* what the GUEST publishes. Opaque here: its
                                   * shape belongs to the guest, and a client
                                   * that parses it does so knowing which guest
                                   * it is talking to. The first uint32 is a
                                   * version stamp the guest bumps — that much
                                   * is contract, and it is all of it. */
    CLOCKWORK_REGION_ASSETS,       /* bulk in: the peer writes, the guest reads. The
                                   * peer's (docs/SEGMENTS.md): a reader is refused
                                   * (CLOCKWORK_E_PERM), an in-process handle has
                                   * no view of it (CLOCKWORK_E_ABSENT) */
    CLOCKWORK_REGION_RETURNS,      /* bulk out: the guest writes, the peer reads; the same rule */
    CLOCKWORK_REGION_TAPS,
    CLOCKWORK_REGION_SCOPE,
    CLOCKWORK_REGION_INGRESS,     /* the arena's ring the engine process writes and
                                   * reads; an in-process handle's only, a segment
                                   * handle is refused (CLOCKWORK_E_PERM) */
    CLOCKWORK_REGION_EGRESS,      /* the ring the engine writes and clients read */
    CLOCKWORK_REGION_NATIVE_STATS,/* the device layer's own account of its callback:
                                   * DSP load average and peak (centi-percent of the
                                   * callback's budget) and callbacks that overran it.
                                   * A flat uint32 array, described by the nativeStats
                                   * table in metrics_schema.h. Zeros on an engine no
                                   * device drives (attach, a worklet). */
    CLOCKWORK_REGION_PARAMS       /* the parameter table, read directly: pass the base
                                   * to clockwork_params_header, or parse the bytes
                                   * docs/PARAMS.md lays out. Writes go through the
                                   * /clockwork/param/ verbs. */
} ClockworkRegionId;

typedef struct ClockworkRegion {
    void*    base;
    uint32_t bytes;
    int      writable;   /* 1 only for the assets area: everything else is the
                          * engine's or the guest's to write */
} ClockworkRegion;

ClockworkStatus clockwork_client_region(ClockworkClient* c, ClockworkRegionId id,
                                        ClockworkRegion* out);

/* Makes the assets area at least `bytes` larger, for a client that has more
 * to stage than it holds. Call it from the thread that stages (it may ask the
 * system for memory), never from an audio callback. The area's base does not
 * move and what is in it stays: ask clockwork_client_region for the new size,
 * and tell the pool (clockwork_asset_pool_extend).
 *
 * CLOCKWORK_E_TOO_BIG: the area cannot be that large. An engine whose area
 * is one size from boot answers this to every call: size that one when the
 * engine is made (docs/MEMORY.md). CLOCKWORK_E_NOMEM: the system refused the
 * memory. CLOCKWORK_E_ABSENT: no assets area. On all three the area is as it
 * was. */
ClockworkStatus clockwork_client_grow_assets(ClockworkClient* c, uint32_t bytes);

/* ── Metrics ─────────────────────────────────────────────────────────────────
 *
 * The counters are a flat array of uint32, described by a schema the engine
 * ships. Read them as a block: field-by-field reads across a live writer give
 * a set of numbers that never existed together.
 */
uint32_t clockwork_client_metrics(ClockworkClient* c, uint32_t* out, uint32_t max);

/* ── The clock ───────────────────────────────────────────────────────────────
 *
 * One coherent snapshot. bpm and beat origin only mean anything together, so
 * they are read together — a client assembling them from separate calls can
 * catch a tempo change between two of them.
 */
typedef struct ClockworkClientClock {
    uint32_t struct_bytes;

    double   bpm;
    double   beat_origin_ntp;
    double   is_playing_at_ntp;
    int32_t  is_playing;
    uint32_t flags;
    int32_t  meter_num;
    int32_t  meter_den;
} ClockworkClientClock;

ClockworkStatus clockwork_client_clock(ClockworkClient* c, ClockworkClientClock* out);

/* Beat at an NTP instant, under a snapshot the caller already has. Pure
 * arithmetic on the values above — here so that every binding does not
 * re-derive it, and so they all agree to the bit. */
double clockwork_client_beat_at(const ClockworkClientClock* clock, double ntp_seconds);

/* ── The sample clock ────────────────────────────────────────────────────────
 *
 * Which frame is heard at which NTP instant, as one snapshot: the engine's
 * frame count where its latest block began, and the NTP at which that frame
 * reaches the listener (rendered output_latency_frames earlier). A client that
 * places a timed message at an exact frame stamps it from these rather than
 * from its own wall clock:
 *
 *   ntp(frame) = dac_ntp + (frame - engine_frames) / sample_rate
 *
 * CLOCKWORK_E_ABSENT until the engine's first block. */
typedef struct ClockworkClientSampleClock {
    uint32_t struct_bytes;

    uint32_t sample_rate;
    uint64_t engine_frames;
    double   dac_ntp;
    uint32_t output_latency_frames;
} ClockworkClientSampleClock;

ClockworkStatus clockwork_client_sample_clock(ClockworkClient* c, ClockworkClientSampleClock* out);

/* What a metric did over a window of the last `buckets` buckets of `level` of
 * the metrics history (metrics_history.h): level 0 is a second a bucket, 1
 * ten seconds, 2 a minute; `metric_offset` is the metric's word in the
 * metrics block (metrics_schema.h). The lowest and highest value seen in the
 * window, the last, the change across it (a counter's count in that time),
 * and how many buckets it found recorded — 0 for a constant, which has no
 * history, or before the engine has rendered a block. CLOCKWORK_E_ABSENT on
 * an arena with no history region. */
typedef struct ClockworkClientMetricWindow {
    uint32_t struct_bytes;
    uint32_t covered;
    int64_t  low;
    int64_t  high;
    int64_t  last;
    int64_t  delta;
} ClockworkClientMetricWindow;

ClockworkStatus clockwork_client_metrics_history(ClockworkClient* c, uint32_t level, uint32_t buckets,
                                                 uint32_t metric_offset, ClockworkClientMetricWindow* out);

/* One bucket of the history, `back` buckets before the current one (0: the
 * current, part-way through): the lowest, highest and last value seen in it.
 * `recorded` is 0 past what the level holds, or for a constant. */
typedef struct ClockworkClientMetricBucket {
    uint32_t struct_bytes;
    uint32_t recorded;
    int64_t  low;
    int64_t  high;
    int64_t  last;
} ClockworkClientMetricBucket;

ClockworkStatus clockwork_client_metrics_history_bucket(ClockworkClient* c, uint32_t level, uint32_t back,
                                                        uint32_t metric_offset, ClockworkClientMetricBucket* out);

/* The NTP instant `frame` is heard at, under a snapshot the caller already
 * has: the formula above, here so that every binding agrees to the bit. */
double clockwork_client_ntp_at_frame(const ClockworkClientSampleClock* clock, uint64_t frame);

/* ── Taps ──────────────────────────────────────────────────────────────────
 *
 * A tap is a ring of audio the engine keeps filling, and reading one is the
 * same three steps wherever it is done: find the slot, ask how far the audible
 * edge has reached, copy a window back from it. Those steps are here, once,
 * rather than in every consumer that draws a waveform.
 *
 * A slot is a small integer. Which slot carries what is between the engine's
 * embedder and its guest — clockwork numbers them and does not name them.
 */
typedef struct ClockworkAudioTapReader {
    uint32_t struct_bytes;
    uint32_t slot;
    void*    _internal;   /* the mapped slot; do not touch */
    uint32_t _ring_frames; /* the engine's ring capacity for the slot; do not touch */
} ClockworkAudioTapReader;

/* Bind a reader to a slot. CLOCKWORK_E_ABSENT when the engine has no such slot
 * — a constrained profile may carry none at all, and a client greys the
 * control rather than drawing zeros. */
ClockworkStatus clockwork_client_audio_tap_open(ClockworkClient* c, uint32_t slot,
                                            ClockworkAudioTapReader* out);

/* Is the slot still live? A slot deactivates across a device switch and comes
 * back; a reader that keeps drawing through that reads silence rather than
 * stale audio, so a caller re-opens when this turns false. */
int clockwork_client_audio_tap_valid(const ClockworkAudioTapReader* r);

/* How many times the slot has gone live. A reader polls, and a slot can be
 * claimed and released between two polls; a reader that noted this and sees
 * another number knows the slot went live in between. Wraps: compare for
 * change only. 0 for a reader bound to nothing. */
uint32_t clockwork_client_audio_tap_activations(const ClockworkAudioTapReader* r);

/* How far the audible edge has reached, in frames since the engine started.
 * Unchanged between calls means nothing new has been rendered — which is the
 * cheap way to skip a redraw. */
uint64_t clockwork_client_audio_tap_audible_end(ClockworkClient* c,
                                            const ClockworkAudioTapReader* r);

/* Copy `frames` ending at `end` into `out`, interleaved.
 *
 * `out` holds frames * channels floats and is ALWAYS fully written: a slot
 * that went away yields silence rather than whatever the buffer held before,
 * so a caller never draws the previous window's audio by accident.
 *
 * The channel count is re-read from the slot as the copy happens and reported
 * through `out_channels`, because sizing a buffer from an earlier read races a
 * slot that reactivated with a different width.
 */
uint32_t clockwork_client_audio_tap_read(ClockworkClient* c, const ClockworkAudioTapReader* r,
                                     uint64_t end, uint32_t frames,
                                     float* out, uint32_t* out_channels);

/* ── The scope ───────────────────────────────────────────────────────────────
 *
 * The device's own two rings: what left for it (CLOCKWORK_TAP_OUT) and what
 * arrived from it (CLOCKWORK_TAP_IN), clockwork_arena.h. Clockwork writes
 * both inside every tick, on every host, whatever the guest does — the
 * audio taps above are the guest's and the tracks'; these are the device's,
 * and they are how a client draws or meters the master mix.
 *
 * Copy the newest `frames` frames of `slot` into `out`, interleaved at the
 * slot's channel count, which comes back through `out_channels`. `out`
 * holds `out_floats` floats, and no more than out_floats / channels frames
 * are copied. Returns the frames copied: fewer than asked when the ring has
 * not yet been written that far, 0 (with `out` untouched) for a slot that
 * is not live or does not exist. */
uint32_t clockwork_client_scope_read(ClockworkClient* c, uint32_t slot, uint32_t frames,
                                     float* out, uint32_t out_floats, uint32_t* out_channels);

/* The scope's shape, from the engine's table, for a client that reads the
 * slots in place (shm_audio_buffer.hpp's reader, which takes `frames` and
 * `channels`): slot `i` lies `slot_bytes * i` from the region's base
 * (CLOCKWORK_REGION_SCOPE), a header of `header_bytes` and a ring of `frames`
 * frames of up to `channels` channels. A core's profile chooses `frames` and
 * `channels`, so a reader built for another engine's are not this one's. */
typedef struct ClockworkScopeShape {
    uint32_t struct_bytes;   /* sizeof(ClockworkScopeShape), for later fields */
    uint32_t slot_count;
    uint32_t slot_bytes;
    uint32_t header_bytes;
    uint32_t frames;
    uint32_t channels;
} ClockworkScopeShape;

/* Fill `out`. E_ARG for a null handle or a struct too small to fill. */
ClockworkStatus clockwork_client_scope_shape(ClockworkClient* c, ClockworkScopeShape* out);

/* ── Copies ──────────────────────────────────────────────────────────────────
 *
 * For a reader that cannot map the engine's memory: a page in a plugin's web
 * view, a page whose engine renders in a worklet with no shared memory. It is
 * handed copies of what it would otherwise read in place, made here, so every
 * host that hands one over sends the same bytes and one reader reads them
 * (js/lib/copy.js).
 *
 * A copy is a ClockworkCopyHeader, then each part asked for and a window per
 * want, in that order, every one starting on an 8-byte boundary:
 *
 *   CLOCKWORK_COPY_ARENA    the arena's header and tables, for a reader that
 *                           has not seen this engine: where every region is
 *   CLOCKWORK_COPY_METRICS  the metrics, the guest's window and the metrics
 *                           history, back to back (a part an arena has not
 *                           got is not there)
 *   CLOCKWORK_COPY_PARAMS   the parameter table's region (docs/PARAMS.md), for
 *                           a panel: whole as it stood at one generation, or,
 *                           when a define kept writing while it was copied,
 *                           with its generation word odd, which a reader of
 *                           the table takes as "read again"
 *   CLOCKWORK_COPY_STATE    the arena up to the end of the guest's window,
 *                           without its audio streams (the scope and tap
 *                           rings, which a reader takes as windows): a
 *                           ClockworkCopyState, then the arena's bytes
 *                           before the audio streams, then its bytes from
 *                           the end of the audio streams to the end of the
 *                           guest's window. The guest's private regions,
 *                           which follow its window, are not in it. A
 *                           reader keeps a block of arena_bytes,
 *                           writes each run at its offset, and reads the
 *                           block as a reader of the arena in place does: the
 *                           tables, the metrics and their history, the
 *                           parameter table, the rings and their cursors, the
 *                           guest's window. It holds everything the three
 *                           parts above hold, so a reader requests it or
 *                           them.
 *   a window per want       a ClockworkCopyWindow, then frames * channels
 *                           floats, interleaved
 *
 * A host makes a copy with the state on the engine's thread, between two
 * blocks, where a sandbox and a worklet make their copies: every region a
 * block writes is then as it was at one moment. An engine's other threads
 * and its clients still store its words meanwhile (a ring's cursors when a
 * message is written or taken, the metrics), so the copy reads those as
 * words, and before the rings' storage: every message the copy's cursors
 * give a reader is whole in the copy. The bytes at and after a ring's head
 * may be part of a message still being written, and a reader of a ring
 * never reads those. Made on another thread while the engine renders, such
 * a copy reads regions as the engine writes them, and the parameter table
 * in it can be half of one generation and half of the next. The other parts
 * and the windows can be requested from any thread.
 *
 * A host that cannot make a copy when one is requested returns the latest
 * copy it has made, and makes the next with this request's parts and wants.
 * A sandboxed engine is such a host: only its render thread reads its
 * memory, so its copies are made as a block ends. A copy can therefore hold
 * other parts than the request named, and a reader takes from each copy the
 * parts its header gives. A reader that starts requests STATE until a copy
 * holds the state. It can be returned one copy twice, and tells by the
 * header's serial.
 *
 * A window is the newest `frames` frames of a tap slot or a scope slot, at
 * most its ring's length: it ends where the writer has reached, keeps the
 * read margin clear of the ring's oldest edge, and is zero-filled at the front
 * where the ring holds nothing, as a reader of the slot in place reads it
 * (shm_tap_stream.hpp's copy_window). A slot that is not live or has not been
 * written, and a slot there is no such thing as, is a window of no channels.
 */
#define CLOCKWORK_COPY_MAGIC   0x59504F43u   /* "COPY", little-endian */
#define CLOCKWORK_COPY_VERSION 2u

enum {
    CLOCKWORK_COPY_ARENA   = 1u << 0,
    CLOCKWORK_COPY_METRICS = 1u << 1,
    CLOCKWORK_COPY_PARAMS  = 1u << 2,
    CLOCKWORK_COPY_STATE   = 1u << 3,
};

typedef enum ClockworkCopySource {
    CLOCKWORK_COPY_TAP   = 1,   /* a tap slot: the guest's, then the tracks' (Taps, above) */
    CLOCKWORK_COPY_SCOPE = 2,   /* the device's scope: CLOCKWORK_TAP_OUT or CLOCKWORK_TAP_IN */
} ClockworkCopySource;

typedef struct ClockworkCopyWant {
    uint32_t source;   /* ClockworkCopySource */
    uint32_t slot;
    uint32_t frames;   /* the newest this many; 0 for the slot's header alone */
} ClockworkCopyWant;

typedef struct ClockworkCopyHeader {
    uint32_t magic;           /* CLOCKWORK_COPY_MAGIC */
    uint32_t version;         /* CLOCKWORK_COPY_VERSION */
    uint32_t bytes;           /* the whole copy, this header included */
    uint32_t generation;      /* the arena's generation word: a reader holding
                               * another generation's tables asks for them again */
    uint32_t arena_bytes;     /* 0 when not asked for */
    uint32_t metrics_bytes;   /* 0 when not asked for */
    uint32_t windows;         /* one a want, in the order wanted */
    uint32_t params_bytes;    /* 0 when not asked for */
    uint32_t state_bytes;     /* the state part, its ClockworkCopyState included; 0 when not requested */
    uint32_t serial;          /* counts the copies made through the handle, from 1 */
} ClockworkCopyHeader;

/* The front of the state part. The arena's bytes [0, audio_offset) follow it,
 * then, on the next 8-byte boundary, its bytes [audio_offset + audio_bytes,
 * state_end). */
typedef struct ClockworkCopyState {
    uint32_t arena_bytes;     /* the whole arena: what a reader's block must hold */
    uint32_t audio_offset;    /* where the audio streams start (CLOCKWORK_AREA_CLOCKWORK_AUDIO) */
    uint32_t audio_bytes;     /* the audio streams, which are not copied */
    uint32_t state_end;       /* where the copied state ends: the end of the guest's window
                               * (CLOCKWORK_AREA_GUEST_PUBLIC), or of clockwork's half for a guest with none */
} ClockworkCopyState;

typedef struct ClockworkCopyWindow {
    uint32_t source;          /* as wanted */
    uint32_t slot;            /* as wanted */
    uint32_t channels;        /* 0: nothing to show, and nothing follows */
    uint32_t frames;          /* frames * channels floats follow */
    uint32_t activations;     /* a tap slot's live spells (clockwork_client_audio_tap_activations); 0 for the scope */
    uint32_t _reserved;
    uint64_t write_position;  /* the frame the writer has reached, counted from the slot's start */
} ClockworkCopyWindow;

/* The most bytes a copy of `parts` and `count` wants can take: what `out`
 * must hold. 0 for a null handle. Over a sandboxed engine it is the size of
 * the copy clockwork_client_copy() would return now. The engine can make a
 * larger one before that call, which then returns 0: read the size again. */
uint32_t clockwork_client_copy_bytes(ClockworkClient* c, uint32_t parts,
                                     const ClockworkCopyWant* wants, uint32_t count);

/* Make the copy in `out`. Returns the bytes written; 0, with nothing promised
 * of `out`, for a null handle, a part this version does not know, or `bytes`
 * fewer than clockwork_client_copy_bytes returns. Of the engine's memory
 * it only reads: any handle, a reader's too, and any thread, but for a copy
 * with the state (above). */
uint32_t clockwork_client_copy(ClockworkClient* c, uint32_t parts,
                               const ClockworkCopyWant* wants, uint32_t count,
                               void* out, uint32_t bytes);

#ifdef __cplusplus
}  /* extern "C" */
#endif
#endif /* CLOCKWORK_CLIENT_H */
