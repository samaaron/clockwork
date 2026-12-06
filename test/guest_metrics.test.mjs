// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
// A guest's metrics declaration is checked where it is supplied.
import { test } from "node:test";
import assert from "node:assert/strict";
import { guestMetrics } from "../js/lib/guest_metrics.js";
import { GUEST_METRICS_COUNT, ENGINE_GUEST_METRICS_BASE } from "../js/lib/metrics_offsets.js";
import { MetricsReader } from "../js/lib/metrics_reader.js";
import { bootEngine, block, haveWasm, testIf, sendToEngine } from "./engine_boot.mjs";
import * as osc from "../js/lib/osc_fast.js";

test("a good declaration is kept, frozen", () => {
  const m = guestMetrics({ growth: { slot: 3, type: "u32", description: "times the pool grew" } });
  assert.equal(m.growth.slot, 3);
  assert.ok(Object.isFrozen(m) && Object.isFrozen(m.growth));
  assert.deepEqual(guestMetrics(undefined), {});
});

test("a slot outside the guest range, a missing slot, or two names on one slot are refused", () => {
  assert.throws(() => guestMetrics({ a: { slot: GUEST_METRICS_COUNT } }), /outside the guest range/);
  assert.throws(() => guestMetrics({ a: { slot: -1 } }), /outside the guest range/);
  assert.throws(() => guestMetrics({ a: {} }), /needs an integer slot/);
  assert.throws(() => guestMetrics({ a: { slot: 1 }, b: { slot: 1 } }), /both claim slot 1/);
});

// A declared metric's value. The guest sets a counter in the engine (DspHost::metric; the dummy guest does it
// when sent /dummy/metric ,ii <slot> <value>), and a reader of the engine's metrics reports it under the declared
// name. A value the page's client gives for a name is reported in place of the counter.
testIf(haveWasm)("a declared metric is the counter the guest set in the engine, unless the client gives a value for its name", async () => {
  const booted = await bootEngine();
  const { x, memory, arenaBase, constants: bc } = booted;
  const reader = new MetricsReader({ mode: "sab", guestMetrics: guestMetrics({
    things: { slot: 5, type: "u32", description: "things the guest counts" },
    pool:   { slot: 6, type: "u32", description: "a number only the page's client has" },
  }) });
  reader.initSharedViews(memory.buffer, arenaBase, bc);
  assert.equal(reader.gatherMetrics({}).things, 0, "no counter set yet");

  sendToEngine(booted, osc.copyEncoded(osc.encodeMessage("/dummy/metric", [{ type: "int", value: 5 }, { type: "int", value: 77 }])));
  for (let i = 0; i < 4; i++) block(x);
  const words = new Uint32Array(memory.buffer, arenaBase + bc.METRICS_START, bc.METRICS_SIZE / 4);
  assert.equal(ENGINE_GUEST_METRICS_BASE, 80);
  assert.equal(words[ENGINE_GUEST_METRICS_BASE + 5], 77, "counter 5 is word 80 + 5 of the engine's metrics");
  assert.equal(reader.gatherMetrics({}).things, 77, "reported under its declared name");
  assert.equal(reader.gatherMetrics({}).pool, 0, "a declared name with no counter and no client value reads 0");

  assert.equal(reader.gatherMetrics({ guestMetrics: { pool: 3 } }).pool, 3, "the client's value for a name");
  assert.equal(reader.gatherMetrics({ guestMetrics: { pool: 3 } }).things, 77, "the engine's counter beside it");
  assert.equal(reader.gatherMetrics({ guestMetrics: { things: 9 } }).things, 9, "the client's value is the one reported");
});
