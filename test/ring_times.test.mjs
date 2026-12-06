// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * ring_times.test.mjs — when the engine took a message off its in ring, read from the records in its arena
 * (js/lib/ring_times.js; src/shared_memory.h, RingTimeRecord).
 *
 * A block that takes messages writes one record: the sequence number of the last message it took, and the block's time.
 * So a message was taken by the oldest record whose sequence number is at or after the message's. The first cases
 * read records written by hand, the last ones an engine's.
 */
import { test } from "node:test";
import assert from "node:assert/strict";

import { ringTimesReader, sequenceAfter } from "../js/lib/ring_times.js";
import { readArena } from "../js/lib/arena.js";
import { engineTimeReader } from "../js/lib/sample_clock.js";
import { bootEngine, block, haveWasm, testIf, sendToEngine } from "./engine_boot.mjs";
import { engineRings } from "../js/lib/ring.js";
import * as osc from "../js/lib/osc_fast.js";

// A reader over a region of `capacity` slots into which `records` ([sequence, seconds] pairs) were written in
// order, as the engine writes them: record i in slot i % capacity. The region lies 64 bytes into its buffer.
function regionOf(capacity, records) {
  const at = 64, headerBytes = 16, recordBytes = 16;
  const buffer = new ArrayBuffer(at + headerBytes + capacity * recordBytes);
  const words = new Uint32Array(buffer, at);
  words[0] = records.length;   // the count's low word; its high word stays 0
  words[2] = capacity;
  records.forEach(([sequence, seconds], i) => {
    const slot = 4 + (i % capacity) * 4;
    words[slot] = sequence;
    words[slot + 2] = Math.round((seconds % 1) * 4294967296);   // NTP 32.32: the fraction is the low word
    words[slot + 3] = Math.floor(seconds);
  });
  return ringTimesReader(buffer, at, { capacity, recordBytes, headerBytes });
}

test("a message's time is the time of the block that took it: the oldest record at or after its sequence number", () => {
  const arrivals = regionOf(8, [[12, 100], [15, 100.5], [20, 101.25]]);
  assert.equal(arrivals.timeOf(13), 100.5, "between two records: the later one's block took it");
  assert.equal(arrivals.timeOf(15), 100.5, "the last message a block took");
  assert.equal(arrivals.timeOf(16), 101.25);
  assert.equal(arrivals.timeOf(20), 101.25);
  assert.equal(arrivals.timeOf(12), 100);
  assert.equal(arrivals.timeOf(3), 100, "before the first record ever written: its block took everything until then");
  assert.equal(arrivals.newest(), 20);
});

test("a message the engine has not taken yet has no time", () => {
  const arrivals = regionOf(8, [[12, 100], [15, 100.5]]);
  assert.equal(arrivals.timeOf(16), null);
  assert.equal(arrivals.timeOf(400), null);
  const none = regionOf(8, []);
  assert.equal(none.timeOf(0), null);
  assert.equal(none.newest(), null, "no block has taken a message");
});

test("a message whose record has been written over has no time", () => {
  // Six records in four slots: the first two are gone, and the oldest kept is the one that ended at 12.
  const arrivals = regionOf(4, [[10, 1], [11, 2], [12, 3], [13, 4], [14, 5], [15, 6]]);
  assert.equal(arrivals.timeOf(15), 6);
  assert.equal(arrivals.timeOf(13), 4);
  assert.equal(arrivals.timeOf(12), 3, "the last message the oldest kept record's block took: that block took it");
  assert.equal(arrivals.timeOf(11), null, "an earlier block may have taken it, and its record is gone");
  assert.equal(arrivals.timeOf(10), null);
});

test("sequence numbers are 32 bits and wrap", () => {
  assert.equal(sequenceAfter(0, 0xFFFFFFFF), true);
  assert.equal(sequenceAfter(0xFFFFFFFF, 0), false);
  assert.equal(sequenceAfter(7, 7), false);
  const arrivals = regionOf(8, [[0xFFFFFFFE, 10], [1, 11]]);
  assert.equal(arrivals.timeOf(0xFFFFFFFE), 10);
  assert.equal(arrivals.timeOf(0xFFFFFFFF), 11);
  assert.equal(arrivals.timeOf(0), 11);
  assert.equal(arrivals.timeOf(1), 11);
  assert.equal(arrivals.timeOf(2), null);
});

test("a time is NTP seconds, to the fraction the engine wrote", () => {
  const arrivals = regionOf(8, [[5, 3974000000.25]]);
  assert.equal(arrivals.timeOf(5), 3974000000.25);
});

const maybe = testIf(haveWasm);

maybe("the arena's table has the arrivals, and a reader finds them by it", async () => {
  const { memory, arenaBase } = await bootEngine();
  const bc = readArena(memory.buffer, arenaBase).constants;
  assert.ok(bc.IN_ARRIVALS_START > 0, "the region is in the table");
  assert.equal(bc.IN_ARRIVALS_SIZE, bc.IN_ARRIVALS_HEADER_BYTES + bc.IN_ARRIVALS_CAPACITY * bc.IN_ARRIVALS_RECORD_BYTES);
  assert.equal(new Uint32Array(memory.buffer, arenaBase + bc.IN_ARRIVALS_START, 3)[2], bc.IN_ARRIVALS_CAPACITY, "the header's capacity");
});

maybe("an engine records each message it takes, with the time of the block that took it", async () => {
  const booted = await bootEngine();
  const { x, memory, arenaBase, constants: bc } = booted;
  const arrivals = ringTimesReader(memory.buffer, arenaBase + bc.IN_ARRIVALS_START,
    { capacity: bc.IN_ARRIVALS_CAPACITY, recordBytes: bc.IN_ARRIVALS_RECORD_BYTES, headerBytes: bc.IN_ARRIVALS_HEADER_BYTES });
  const engineNow = engineTimeReader();
  const now = () => engineNow({ sharedBuffer: memory.buffer, arenaBase, bufferConstants: bc });
  const { ingress } = engineRings(memory.buffer, arenaBase, bc);
  const nextSequence = () => Atomics.load(ingress.words, ingress.sequence) >>> 0;   // the sequence number of the next message written
  for (let i = 0; i < 4; i++) block(x);   // the boot's messages are taken first

  const message = osc.copyEncoded(osc.encodeMessage("/clockwork/unknown-verb-for-the-record", [{ type: "int", value: 1 }]));
  const first = nextSequence();
  sendToEngine(booted, message);
  sendToEngine(booted, message);
  assert.equal(arrivals.timeOf(first), null, "written, and no block has run: not taken yet");

  block(x);
  const took = now();
  assert.ok(took > 0, "the engine has published a block");
  assert.equal(arrivals.newest(), (first + 1) >>> 0, "the block took both");
  for (const sequence of [first, (first + 1) >>> 0]) {
    const time = arrivals.timeOf(sequence);
    assert.ok(time !== null && Math.abs(time - took) < 0.001, `message ${sequence} at ${time}, the block at ${took}`);
  }

  // A message sent later is taken by a later block, at a later time.
  for (let i = 0; i < 8; i++) block(x);
  sendToEngine(booted, message);
  block(x);
  const later = arrivals.timeOf((first + 2) >>> 0);
  assert.ok(later !== null && Math.abs(later - now()) < 0.001 && later > arrivals.timeOf(first), `the later message at ${later}`);
});

maybe("an engine records each reply it writes, with the time of the block that wrote it", async () => {
  const booted = await bootEngine();
  const { x, memory, arenaBase, constants: bc } = booted;
  assert.ok(bc.OUT_DEPARTURES_START > bc.IN_ARRIVALS_START, "the region is in the table, after the arrivals");
  const departures = ringTimesReader(memory.buffer, arenaBase + bc.OUT_DEPARTURES_START,
    { capacity: bc.OUT_DEPARTURES_CAPACITY, recordBytes: bc.OUT_DEPARTURES_RECORD_BYTES, headerBytes: bc.OUT_DEPARTURES_HEADER_BYTES });
  const engineNow = engineTimeReader();
  const now = () => engineNow({ sharedBuffer: memory.buffer, arenaBase, bufferConstants: bc });
  const { egress } = engineRings(memory.buffer, arenaBase, bc);
  const nextSequence = () => Atomics.load(egress.words, egress.sequence) >>> 0;   // the sequence number of the next reply written
  for (let i = 0; i < 4; i++) block(x);   // the replies written at boot are recorded first

  // The dummy guest answers a ping with a pong in the block that takes the ping.
  const ping = osc.copyEncoded(osc.encodeMessage("/dummy/ping", []));
  const first = nextSequence();
  sendToEngine(booted, ping);
  sendToEngine(booted, ping);
  assert.equal(departures.timeOf(first), null, "no block has run: nothing is written yet");

  block(x);
  const wrote = now();
  assert.equal(nextSequence(), (first + 2) >>> 0, "the block wrote two pongs");
  assert.equal(departures.newest(), (first + 1) >>> 0);
  for (const sequence of [first, (first + 1) >>> 0]) {
    const time = departures.timeOf(sequence);
    assert.ok(time !== null && Math.abs(time - wrote) < 0.001, `reply ${sequence} at ${time}, the block at ${wrote}`);
  }

  // A block that writes nothing records nothing, and a reply written later has a later time.
  for (let i = 0; i < 8; i++) block(x);
  assert.equal(departures.newest(), (first + 1) >>> 0);
  sendToEngine(booted, ping);
  block(x);
  const later = departures.timeOf((first + 2) >>> 0);
  assert.ok(later !== null && Math.abs(later - now()) < 0.001 && later > departures.timeOf(first), `the later reply at ${later}`);
});
