// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//
// Copies of the engine's memory (clockwork_client_copy, js/lib/copy.js), for
// a page that cannot read it in place.
//
//   - a scope slot is read by the tap's rule (scope_slot.js, tap_slot.js
//     ringWindow): the newest frames, clear of the oldest edge, zero-filled
//     at the front; nothing for a slot that is off or unwritten
//   - the C copy of a booted engine holds what JavaScript reads in place: the
//     arena's tables (the same constants), the metrics, the guest window and
//     the metrics history byte for byte, and each window wanted — a tap's
//     and the device scope's — sample for sample, whether its ring has
//     wrapped or not; a slot with nothing to show, or none, is a window of
//     no channels; a buffer too small is refused
//   - a Clockwork whose engine is elsewhere (mode "copies") reads its taps,
//     the device scope and its metrics from the copies its host hands it,
//     and asks for the windows it was asked for and no others
import { test } from "node:test";
import assert from "node:assert/strict";

import { readTapSlot, tapSlotViews, SLOT } from "../js/lib/tap_slot.js";
import { readScopeSlot, scopeSlotViews, SCOPE_SLOT } from "../js/lib/scope_slot.js";
import { readCopy, placeState, encodeWants, CopyReader, COPY, COPY_PART, COPY_SOURCE } from "../js/lib/copy.js";
import { readArena } from "../js/lib/arena.js";
import { readParams } from "../js/lib/params.js";
import { Clockwork } from "../js/clockwork.js";
import { bootEngine, block, haveWasm, testIf, sendToEngine } from "./engine_boot.mjs";
import { engineRings, RingTap } from "../js/lib/ring.js";
import * as osc from "../js/lib/osc_fast.js";
import { arrivalsReader } from "../js/lib/arrivals.js";
import { SAB_METRICS_WORDS } from "../js/lib/metrics_offsets.js";

const maybe = testIf(haveWasm, "dist/wasm/clockwork.wasm");

// A scope slot's producer: enable at `channels`, then a ramp of `count` frames from frame 0.
function writeScope(v, count, { channels = 2, capacity = v.ringFrames } = {}) {
  v.meta[SCOPE_SLOT.SAMPLE_RATE] = 48000;
  v.meta[SCOPE_SLOT.CHANNELS] = channels;
  v.meta[SCOPE_SLOT.CAPACITY] = capacity;
  for (let f = Math.max(0, count - capacity); f < count; f++) {
    const at = (f % capacity) * channels;
    for (let c = 0; c < channels; c++) v.data[at + c] = c ? -f : f;
  }
  Atomics.store(v.cursor, 0, BigInt(count));
  Atomics.store(v.meta, SCOPE_SLOT.ENABLED, 1);
}

// A tap slot's producer, as tap_slot.test.mjs's: claim, then a ramp of `count` frames.
function writeTap(v, count, channels = 2) {
  Atomics.store(v.meta, SLOT.CHANNELS, channels);
  Atomics.store(v.meta, SLOT.CAPACITY, v.ringFrames);
  Atomics.add(v.meta, SLOT.ACTIVATIONS, 1);
  for (let f = Math.max(0, count - v.ringFrames); f < count; f++) {
    const at = (f % v.ringFrames) * channels;
    for (let c = 0; c < channels; c++) v.data[at + c] = c ? -f - 0.5 : f + 0.5;
  }
  Atomics.store(v.cursor, 0, BigInt(count));
  Atomics.store(v.meta, SLOT.STATE, 1);
}

test("a scope slot is read by the tap's rule", () => {
  const FRAMES = 64, HEADER = 32;
  const make = () => scopeSlotViews(new ArrayBuffer(8 + HEADER + FRAMES * 2 * 4), 8, { headerBytes: HEADER, frames: FRAMES, channels: 2 });

  const off = make();
  assert.equal(readScopeSlot(off, 16), null, "a slot that is off has nothing");
  writeScope(off, 0);
  assert.equal(readScopeSlot(off, 16), null, "nor one with nothing written");

  const young = make();
  writeScope(young, 10);
  const w = readScopeSlot(young, 16);
  assert.equal(w.frames, 16);
  assert.equal(w.channels, 2);
  assert.equal(w.writePosition, 10n);
  assert.deepEqual([...w.interleaved.slice(0, 12)], new Array(12).fill(0), "zero-filled where nothing was written");
  assert.deepEqual([...w.interleaved.slice(12, 16)], [0, -0, 1, -1]);
  assert.deepEqual([...w.interleaved.slice(-2)], [9, -9], "ends where the writer reached");

  const wrapped = make();
  writeScope(wrapped, 1000);
  const all = readScopeSlot(wrapped, 1000);
  assert.equal(all.frames, FRAMES, "no more than the ring");
  // the margin: a quarter of a ring this small stays clear of its oldest edge
  const margin = FRAMES / 4;
  assert.deepEqual([...all.interleaved.slice(0, margin * 2)], new Array(margin * 2).fill(0));
  assert.equal(all.interleaved[margin * 2], 1000 - FRAMES + margin);
  assert.deepEqual([...all.interleaved.slice(-2)], [999, -999]);

  const wide = make();
  writeScope(wide, 10, { channels: 3, capacity: 32 });
  assert.equal(readScopeSlot(wide, 4), null, "a header wider than the ring is not believed");
});

maybe("the C copy holds what JavaScript reads in place", async () => {
  const { x, memory, arenaBase, constants: bc, handle } = await bootEngine();
  const buffer = memory.buffer;
  assert.ok(bc.TAPS_SLOTS >= 4, "the engine has tap slots to copy");

  const tapViews = (i) => tapSlotViews(buffer, arenaBase + bc.TAPS_START + bc.TAPS_HEADER_SIZE + i * bc.TAP_SLOT_SIZE,
    { headerBytes: bc.TAP_SLOT_HEADER_SIZE, ringFrames: bc.TAP_RING_FRAMES, channels: bc.TAP_CHANNELS });
  const scopeViews = (i) => scopeSlotViews(buffer, arenaBase + bc.SCOPE_START + i * bc.SCOPE_SLOT_SIZE,
    { headerBytes: bc.SCOPE_HEADER_SIZE, frames: bc.SCOPE_FRAMES, channels: bc.SCOPE_CHANNELS });

  const young = tapViews(1), wrapped = tapViews(3), out = scopeViews(bc.SCOPE_OUT_SLOT);
  writeTap(young, 700);
  writeTap(wrapped, bc.TAP_RING_FRAMES * 2 + 123);
  writeScope(out, bc.SCOPE_FRAMES + 4321);
  // the metrics carry something to see: a word in each part
  new Uint32Array(buffer, arenaBase + bc.METRICS_START, 1)[0] = 0xC0FFEE;
  new Uint32Array(buffer, arenaBase + bc.GUEST_WINDOW_START + 4, 1)[0] = 0xBEEF;

  const wants = [
    { source: COPY_SOURCE.TAP, slot: 1, frames: 1200 },
    { source: COPY_SOURCE.TAP, slot: 3, frames: 12000 },
    { source: COPY_SOURCE.TAP, slot: 2, frames: 512 },              // a slot no one has claimed
    { source: COPY_SOURCE.SCOPE, slot: bc.SCOPE_OUT_SLOT, frames: 2048 },
    { source: COPY_SOURCE.SCOPE, slot: bc.SCOPE_IN_SLOT, frames: 64 },   // a device with no input
    { source: COPY_SOURCE.TAP, slot: 4096, frames: 8 },             // no such slot
  ];
  const encoded = encodeWants(wants);
  const wantsAt = x.malloc(encoded.byteLength);
  new Uint32Array(buffer, wantsAt, encoded.length).set(encoded);
  const parts = COPY_PART.ARENA | COPY_PART.METRICS;
  const size = x.clockwork_client_copy_bytes(handle, parts, wantsAt, wants.length);
  assert.ok(size > 0, "a copy has a size");
  const at = x.malloc(size);
  assert.equal(x.clockwork_client_copy(handle, parts, wantsAt, wants.length, at, size - 1), 0, "a buffer too small is refused");
  const written = x.clockwork_client_copy(handle, parts, wantsAt, wants.length, at, size);
  assert.ok(written > 0 && written <= size, `the copy was made (${written} of ${size})`);
  const copy = readCopy(memory.buffer.slice(at, at + written));

  assert.deepEqual(readArena(copy.arena, 0).constants, bc, "the arena part is the engine's tables");
  const inPlace = (start, n) => new Uint8Array(memory.buffer.slice(arenaBase + start, arenaBase + start + n));
  const expected = new Uint8Array(bc.METRICS_SIZE + bc.GUEST_WINDOW_SIZE + bc.METRICS_HISTORY_SIZE);
  expected.set(inPlace(bc.METRICS_START, bc.METRICS_SIZE), 0);
  expected.set(inPlace(bc.GUEST_WINDOW_START, bc.GUEST_WINDOW_SIZE), bc.METRICS_SIZE);
  if (bc.METRICS_HISTORY_SIZE) expected.set(inPlace(bc.METRICS_HISTORY_START, bc.METRICS_HISTORY_SIZE), bc.METRICS_SIZE + bc.GUEST_WINDOW_SIZE);
  assert.deepEqual(new Uint8Array(copy.metrics), expected, "the metrics part is the metrics, the window and the history");
  assert.equal(new Uint32Array(copy.metrics, 0, 1)[0], 0xC0FFEE);

  assert.equal(copy.windows.length, wants.length, "a window for each want, in order");
  copy.windows.forEach((w, i) => { assert.equal(w.source, wants[i].source); assert.equal(w.slot, wants[i].slot); });
  const same = (got, want, what) => {
    assert.equal(got.frames, want.frames, `${what}: frames`);
    assert.equal(got.channels, want.channels, `${what}: channels`);
    assert.equal(got.writePosition, want.writePosition, `${what}: where the writer reached`);
    assert.deepEqual([...got.interleaved], [...want.interleaved], `${what}: the samples`);
  };
  same(copy.windows[0].window, readTapSlot(young, 1200), "a tap that has not wrapped");
  same(copy.windows[1].window, readTapSlot(wrapped, 12000), "a tap that has wrapped");
  assert.equal(copy.windows[0].activations, 1, "a tap's live spells");
  assert.equal(copy.windows[2].window, null, "a tap no one has claimed has nothing to show");
  same(copy.windows[3].window, readScopeSlot(out, 2048), "the device scope");
  assert.equal(copy.windows[4].window, readScopeSlot(scopeViews(bc.SCOPE_IN_SLOT), 64), "the input scope as JavaScript reads it");
  assert.equal(copy.windows[5].window, null, "no such slot has nothing to show");

  const bare = x.clockwork_client_copy(handle, 0, 0, 0, at, size);
  const empty = readCopy(memory.buffer.slice(at, at + bare));
  assert.deepEqual([empty.arena, empty.metrics, empty.windows.length], [null, null, 0], "nothing asked for, nothing copied");
});

// The host of a Clockwork in copies mode. A plugin answers over its custom scheme; this one calls into the engine.
// `requests` gets each request's parts and wants.
function hostOf({ x, memory, handle }, requests = []) {
  return {
    async fetch(parts, wants) {
      requests.push({ parts, wants: [...wants] });
      const wantsAt = x.clockwork_worklet_alloc(Math.max(4, wants.byteLength));
      new Uint32Array(memory.buffer, wantsAt, wants.length).set(wants);
      const count = wants.length / 3;
      const size = x.clockwork_client_copy_bytes(handle, parts, wantsAt, count);
      const at = x.clockwork_worklet_alloc(size);
      const n = x.clockwork_client_copy(handle, parts, wantsAt, count, at, size);
      const out = memory.buffer.slice(at, at + n);
      x.clockwork_worklet_free(at); x.clockwork_worklet_free(wantsAt);
      return out;
    },
  };
}

// Polls `read` every 10 ms for 2 s and returns its first truthy result.
async function eventually(read, what) {
  for (let i = 0; i < 200; i++) {
    const got = read();
    if (got) return got;
    await new Promise((r) => setTimeout(r, 10));
  }
  assert.fail(`${what} never came`);
}

// The engine's records of when it took each message off its in ring, read where they lie.
function arrivalsIn({ memory, arenaBase, constants: bc }) {
  return arrivalsReader(memory.buffer, arenaBase + bc.IN_ARRIVALS_START,
    { capacity: bc.IN_ARRIVALS_CAPACITY, recordBytes: bc.IN_ARRIVALS_RECORD_BYTES, headerBytes: bc.IN_ARRIVALS_HEADER_BYTES });
}

maybe("in copies mode a message is raised once the engine has taken it, with the time of the block that took it", async (t) => {
  // A copy of the engine's state can hold a message that is on the ring and not yet taken, and the page sees a
  // message some copies after the engine took it. Either way its timestamp is the time of the block that took it,
  // so a bundle's time tag less the timestamp is how far ahead of its time the engine had it.
  const booted = await bootEngine();
  const requests = [];
  const engine = new Clockwork({ mode: "copies", copies: hostOf(booted, requests) });
  t.after(() => engine.destroy());
  const sent = [];
  engine.on("out:osc", (e) => sent.push(e));
  await engine.init();
  await eventually(() => requests.length >= 3, "three copies with the state");

  // On the ring, and no block runs: the client takes copies that hold the message and raises nothing.
  sendToEngine(booted, osc.copyEncoded(osc.encodeMessage("/clockwork/unknown-verb-held", [{ type: "int", value: 1 }])), 31);
  const copies = requests.length;
  await eventually(() => requests.length >= copies + 3, "three more copies");
  assert.equal(sent.length, 0, "the engine has not taken the message");

  // A block takes it, and more blocks run before the next copy.
  for (let i = 0; i < 6; i++) block(booted.x);
  await eventually(() => sent.length >= 1, "the message, once a block has taken it");
  assert.equal(sent[0].sourceId, 31);
  assert.ok(sent[0].timestamp > 0, "the engine had published a block");
  assert.equal(sent[0].timestamp, arrivalsIn(booted).timeOf(sent[0].sequence), "the time of the block that took it, not of the copy");
});

maybe("in copies mode the messages into and out of the engine are raised as events, from the page's block of the arena", async (t) => {
  const booted = await bootEngine();
  const { x, memory, arenaBase, constants: bc } = booted;
  // The same rings watched in place, as shared-memory mode's workers watch them. The events must equal these.
  const inPlace = engineRings(memory.buffer, arenaBase, bc);
  const watching = { ingress: new RingTap(inPlace.ingress), egress: new RingTap(inPlace.egress), nrtEgress: new RingTap(inPlace.nrtEgress) };

  const requests = [];
  const engine = new Clockwork({ mode: "copies", copies: hostOf(booted, requests) });
  t.after(() => engine.destroy());
  const sent = [], heard = [], heardBytes = [];
  engine.on("out:osc", (e) => sent.push(e));
  engine.on("in", (msg) => heard.push(msg));
  engine.on("in:osc", (e) => heardBytes.push({ sequence: e.sequence, bytes: [...e.oscData], timestamp: e.timestamp }));
  await engine.init();
  // The rings are watched from the second copy that holds the state, and a frame later the client has taken it.
  await eventually(() => requests.filter((a) => a.parts === COPY_PART.STATE).length >= 3, "three copies with the state");

  // Two messages into the engine, then blocks for it to take them and answer the sync.
  const status = osc.copyEncoded(osc.encodeMessage("/clockwork/unknown-verb-for-the-log", [{ type: "int", value: 7 }]));
  const sync = osc.copyEncoded(osc.encodeMessage("/clockwork/sync", [{ type: "int", value: 42 }]));
  sendToEngine(booted, status, 11);
  sendToEngine(booted, sync, 12);
  for (let i = 0; i < 4; i++) block(x);

  await eventually(() => sent.length >= 2 && heard.some((m) => m[0] === "/clockwork/synced"), "the two messages sent and the sync's answer");
  // what went in: the bytes, the sender's token and the ring's sequence numbers, as a tap in place has them
  const wentIn = [];
  watching.ingress.poll(0, (token, offset, length, sequence) => wentIn.push({ token, sequence, bytes: [...inPlace.ingress.bytes.subarray(offset, offset + length)] }));
  assert.deepEqual(sent.map((e) => ({ token: e.sourceId, sequence: e.sequence, bytes: [...e.oscData] })), wentIn);
  assert.deepEqual(wentIn.map((m) => m.token), [11, 12]);
  // each has the time of the block that took it, as the engine's records give it where they lie
  const arrivals = arrivalsIn(booted);
  assert.deepEqual(sent.map((e) => e.timestamp), sent.map((e) => arrivals.timeOf(e.sequence)), "each timestamp is the time of the block that took the message");
  assert.ok(sent.every((e) => e.timestamp > 0), "and the engine had published a block");
  // what came out: every frame on the two egress rings, in each ring's order, byte for byte
  const cameOut = [];
  for (const name of ["egress", "nrtEgress"]) {
    watching[name].poll(0, (token, offset, length, sequence, time) => { cameOut.push({ sequence, bytes: [...inPlace[name].bytes.subarray(offset, offset + length)], timestamp: time }); });
  }
  assert.ok(cameOut.length > 0, "the engine answered on an egress ring");
  assert.deepEqual(heardBytes, cameOut, "the 'in:osc' events are the egress rings' frames, each with the time its frame carries");
  // A reply's time is the engine's time when it wrote the reply. The sync is answered by the block that takes it,
  // so its answer has the time that block took the sync at.
  const answer = heardBytes.find((m) => new TextDecoder().decode(new Uint8Array(m.bytes)).startsWith("/clockwork/synced"));
  assert.equal(answer.timestamp, arrivals.timeOf(sent[1].sequence), "the sync's answer was written in the block that took the sync");
  assert.deepEqual(heard.find((m) => m[0] === "/clockwork/synced").slice(1), [42], "and the sync's answer is raised as 'in'");

});

maybe("in copies mode the rings are watched from a state made after the client started, whichever copy its host returns first", async (t) => {
  // A host that cannot copy when a copy is requested (a sandboxed engine) returns the latest copy it made. To a
  // client that starts, that can be an old one, and more than once. This host returns a copy made before a message
  // went into the engine, twice, and from then on the engine's state as it is.
  const booted = await bootEngine();
  const live = hostOf(booted);
  const old = await live.fetch(COPY_PART.STATE, encodeWants([]));
  sendToEngine(booted, osc.copyEncoded(osc.encodeMessage("/clockwork/unknown-verb-before", [{ type: "int", value: 1 }])), 21);
  for (let i = 0; i < 4; i++) block(booted.x);

  let fetched = 0;
  const engine = new Clockwork({ mode: "copies", copies: { fetch: async (parts, wants) => (fetched++ < 2 ? old.slice(0) : live.fetch(parts, wants)) } });
  t.after(() => engine.destroy());
  const sent = [];
  engine.on("out:osc", (e) => sent.push(e.sourceId));
  await engine.init();
  // The client requests one copy at a time: when it requests the fifth, it has taken two of the engine's state as it is.
  await eventually(() => fetched >= 5, "copies of the engine's state as it is");

  sendToEngine(booted, osc.copyEncoded(osc.encodeMessage("/clockwork/unknown-verb-after", [{ type: "int", value: 2 }])), 22);
  for (let i = 0; i < 4; i++) block(booted.x);
  await eventually(() => sent.includes(22), "the message sent after the client started");
  assert.deepEqual(sent, [22], "the message that went in before the client started is not raised");
});

maybe("a Clockwork whose engine is elsewhere reads the copies its host returns", async (t) => {
  const { x, memory, arenaBase, constants: bc, handle } = await bootEngine();
  const buffer = memory.buffer;
  const tap = tapSlotViews(buffer, arenaBase + bc.TAPS_START + bc.TAPS_HEADER_SIZE + 2 * bc.TAP_SLOT_SIZE,
    { headerBytes: bc.TAP_SLOT_HEADER_SIZE, ringFrames: bc.TAP_RING_FRAMES, channels: bc.TAP_CHANNELS });
  const scope = scopeSlotViews(buffer, arenaBase + bc.SCOPE_START + bc.SCOPE_OUT_SLOT * bc.SCOPE_SLOT_SIZE,
    { headerBytes: bc.SCOPE_HEADER_SIZE, frames: bc.SCOPE_FRAMES, channels: bc.SCOPE_CHANNELS });
  writeTap(tap, 5000);
  writeScope(scope, 9000);
  new Uint32Array(buffer, arenaBase + bc.METRICS_START, 1)[0] = 0xC0FFEE;   // no block has run: a word to see
  // and bytes to see in the guest's window, which this engine's guest leaves empty
  if (bc.GUEST_WINDOW_SIZE >= 4) new Uint8Array(buffer, arenaBase + bc.GUEST_WINDOW_START, 4).set([0x53, 0x43, 0x4E, 0x54]);

  const requests = [];
  const engine = new Clockwork({ mode: "copies", copies: hostOf({ x, memory, handle }, requests) });
  t.after(() => engine.destroy());   // its copies stop with it, pass or fail
  await engine.init();
  assert.equal(requests[0].parts, COPY_PART.STATE, "the first copy requests the engine's state");

  const until = async (read, what) => {
    for (let i = 0; i < 200; i++) {
      const got = read();
      if (got) return got;
      await new Promise((r) => setTimeout(r, 10));
    }
    assert.fail(`${what} never came`);
  };
  same(await until(() => engine.getTap(2, 1500), "the tap"), readTapSlot(tap, 1500), "a tap");
  same(await until(() => engine.getDeviceScope(bc.SCOPE_OUT_SLOT, 2048), "the scope"), readScopeSlot(scope, 2048), "the device scope");
  assert.equal(await until(() => engine.getTapActivations(2), "the activations"), 1);
  const metrics = await until(() => engine.getMetricsArray()?.[0] === 0xC0FFEE ? engine.getMetricsArray() : null, "the metrics");
  assert.equal(metrics[0], 0xC0FFEE, "the metrics are the engine's");
  const last = requests.at(-1);
  assert.deepEqual(new Set(chunks(last.wants).map((w) => w.join(":"))),
    new Set([`${COPY_SOURCE.TAP}:2:1500`, `${COPY_SOURCE.SCOPE}:${bc.SCOPE_OUT_SLOT}:2048`]),
    "it asks for what was read, at the most that was asked for");
  // The parameter table (docs/PARAMS.md), for a panel in such a page: it is in the state, read from the page's block.
  const table = await until(() => engine.params(), "the parameter table");
  const inPlace = readParams(buffer, arenaBase + bc.PARAMS_START, 8, bc.PARAMS_SIZE);
  assert.deepEqual([table.capacity, table.generation, table.torn], [inPlace.capacity, inPlace.generation, false], "the table is the engine's");
  assert.ok(requests.every((a) => (a.parts & ~COPY_PART.STATE) === 0), "no copy requests the arena's tables, the metrics or the table as parts");
  // Every region of the state that the client reads for a page, against the engine's memory read in place: the
  // guest's window, the parameter table's region and all of the metrics' words.
  const same8 = (got, want, what) => assert.equal(Buffer.compare(Buffer.from(got.buffer, got.byteOffset, got.byteLength), Buffer.from(want.buffer, want.byteOffset, want.byteLength)), 0, what);
  const view = (r) => new Uint8Array(r.buffer, r.offset, r.size);
  same8(view(engine.readWindow()), new Uint8Array(buffer, arenaBase + bc.GUEST_WINDOW_START, bc.GUEST_WINDOW_SIZE), "the guest's window");
  same8(view(engine.readParamsRegion()), new Uint8Array(buffer, arenaBase + bc.PARAMS_START, bc.PARAMS_SIZE), "the parameter table's region");
  // The words of the metrics that Clockwork writes. The engine's block goes on with the guest's counters, which the client
  // reports under their declared names (guest_metrics.test.mjs).
  const words = SAB_METRICS_WORDS;
  assert.deepEqual([...engine.getMetricsArray().subarray(0, words)], [...new Uint32Array(buffer, arenaBase + bc.METRICS_START, words)], "every one of clockwork's words of the metrics");
  // The state is requested about 15 times a second, not with every frame.
  assert.ok(requests.filter((a) => a.parts === 0).length > 0, "every copy requested the state");
  assert.throws(() => engine.send("/status"), /copies mode/, "it sends nothing: the engine is its host's");
  await assert.rejects(engine.enableMidi(), /copies mode/);

  function same(got, want, what) {
    assert.equal(got.frames, want.frames, `${what}: frames`);
    assert.equal(got.writePosition, want.writePosition, `${what}: where the writer reached`);
    assert.deepEqual([...got.interleaved], [...want.interleaved], `${what}: the samples`);
  }
  function chunks(words) {
    const out = [];
    for (let i = 0; i < words.length; i += 3) out.push(words.slice(i, i + 3));
    return out;
  }
});

test("a copy's parameter table is read, and asked for only while it is read", () => {
  // header, then a table part of 24 bytes (to the next 8), no windows
  const table = Uint8Array.from({ length: 21 }, (_, i) => i + 1);
  const buffer = new ArrayBuffer(COPY.HEADER_BYTES + 24);
  new Uint32Array(buffer, 0, 8).set([COPY.MAGIC, COPY.VERSION, COPY.HEADER_BYTES + 24, 7, 0, 0, 0, table.length]);
  new Uint8Array(buffer, COPY.HEADER_BYTES, table.length).set(table);
  const copy = readCopy(buffer);
  assert.deepEqual([...new Uint8Array(copy.params)], [...table], "the table's bytes, and no more");

  let now = 0;
  const reader = new CopyReader({ wantFor: 1000, now: () => now });
  assert.equal(reader.wants().params, false, "no table until it is read");
  assert.equal(reader.params(), null, "nothing before a copy");
  assert.equal(reader.wants().params, true);
  reader.take(copy);
  assert.deepEqual([...new Uint8Array(reader.params())], [...table]);
  now = 1500;
  assert.equal(reader.wants().params, false, "a table not read for a while is let go");
  assert.equal(COPY_PART.PARAMS, 4);
});

test("a copy's state is the arena's bytes before and after the audio streams, each placed at its offset", () => {
  // An arena of 72 bytes whose audio streams are its bytes 20 to 43 and whose state ends at byte 64 (the last 8 are
  // the guest's private bytes). The state part: four words, the 20 bytes before (to the next 8), the 20 bytes after.
  // A window follows it.
  const arena = 72, audioOffset = 20, audioBytes = 24, stateEnd = 64;
  const after = stateEnd - audioOffset - audioBytes;
  const stateBytes = COPY.STATE_HEADER_BYTES + 24 + after;
  const windowAt = COPY.HEADER_BYTES + 64;   // the state part, to the next 8
  const bytes = windowAt + COPY.WINDOW_HEADER_BYTES;
  const buffer = new ArrayBuffer(bytes);
  new Uint32Array(buffer, 0, 10).set([COPY.MAGIC, COPY.VERSION, bytes, 7, 0, 0, 1, 0, stateBytes, 41]);
  new Uint32Array(buffer, COPY.HEADER_BYTES, 4).set([arena, audioOffset, audioBytes, stateEnd]);
  const bytesOf = new Uint8Array(buffer);
  for (let i = 0; i < audioOffset; i++) bytesOf[COPY.HEADER_BYTES + COPY.STATE_HEADER_BYTES + i] = 100 + i;
  for (let i = 0; i < after; i++) bytesOf[COPY.HEADER_BYTES + COPY.STATE_HEADER_BYTES + 24 + i] = 200 + i;
  new Uint32Array(buffer, windowAt, 2).set([COPY_SOURCE.TAP, 3]);

  const copy = readCopy(buffer);
  assert.deepEqual([copy.state.arenaBytes, copy.state.audioOffset, copy.state.audioBytes, copy.state.stateEnd], [arena, audioOffset, audioBytes, stateEnd]);
  assert.equal(copy.arena, null);
  assert.equal(copy.metrics, null);
  assert.equal(copy.serial, 41, "the header's count of copies made");
  assert.deepEqual(copy.windows.map((w) => [w.source, w.slot, w.window]), [[COPY_SOURCE.TAP, 3, null]], "the window after the state is read");

  // a reader's block of the arena: the runs are written where they lie in the arena, and the audio streams are not touched
  const block = new Uint8Array(arena).fill(7);
  placeState(block, copy.state);
  assert.deepEqual([...block.subarray(0, 20)], Array.from({ length: 20 }, (_, i) => 100 + i));
  assert.deepEqual([...block.subarray(20, 44)], new Array(24).fill(7));
  assert.deepEqual([...block.subarray(44, 64)], Array.from({ length: 20 }, (_, i) => 200 + i));
  assert.deepEqual([...block.subarray(64)], new Array(8).fill(7), "the bytes after the state's end are not touched");
  assert.equal(readCopy(buffer.slice(0)).state.before.byteLength, 20);
  assert.equal(COPY_PART.STATE, 8);

  // a state part cut short is refused
  const short = buffer.slice(0);
  new Uint32Array(short, 0, 10)[8] = stateBytes - 8;
  assert.throws(() => readCopy(short), /a copy's state holds fewer bytes than its header gives/);
  const outside = buffer.slice(0);
  new Uint32Array(outside, COPY.HEADER_BYTES, 4)[3] = arena + 8;
  assert.throws(() => readCopy(outside), /a copy's state ends outside its arena/);
});

test("a reader asks for what it read lately and no more", () => {
  let now = 0;
  const reader = new CopyReader({ wantFor: 1000, now: () => now });
  assert.equal(reader.window(COPY_SOURCE.TAP, 3, 1200), null, "nothing before a copy");
  reader.window(COPY_SOURCE.TAP, 3, 12000);
  reader.window(COPY_SOURCE.SCOPE, 0, 2048);
  assert.deepEqual(reader.wants().wants.map(({ source, slot, frames }) => [source, slot, frames]),
    [[COPY_SOURCE.TAP, 3, 12000], [COPY_SOURCE.SCOPE, 0, 2048]], "the most asked of each slot");
  assert.equal(reader.wants().metrics, false, "no metrics until they are read");
  reader.metrics();
  assert.equal(reader.wants().metrics, true);
  now = 1500;
  reader.window(COPY_SOURCE.SCOPE, 0, 2048);
  assert.deepEqual(reader.wants().wants.map(({ slot }) => slot), [0], "a slot not read for a while is let go");
  assert.equal(reader.wants().metrics, false);
});
