// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//
// The audio worklet's processor (js/workers/clockwork_audio_worklet.js) under Node: AudioWorkletProcessor and
// registerProcessor are stubbed, and the class is called directly.
import { test } from "node:test";
import assert from "node:assert/strict";

const sent = [];
globalThis.AudioWorkletProcessor = class { constructor() { this.port = { postMessage: (m) => sent.push(m), close() {} }; } };
let Processor = null;
globalThis.registerProcessor = (_, cls) => { Processor = cls; };
globalThis.sampleRate = 48000;
globalThis.currentTime = 0;
await import("../js/workers/clockwork_audio_worklet.js");

test("a worklet stopped by its stop word still answers 'retire', so shutdown() does not wait out RETIRE_ACK_TIMEOUT_MS", async () => {
  // In SAB mode shutdown() sets the stop word and posts 'retire'; process() usually sees the word first. The
  // worklet then ignored the message, never answered 'retired', and every SAB shutdown waited 250 ms for it.
  const p = new Processor();
  p.stopWord = new Int32Array(new SharedArrayBuffer(4));
  Atomics.store(p.stopWord, 0, 1);
  assert.equal(p.process([], [[new Float32Array(128)]], {}), false, "process() stops on the stop word");
  sent.length = 0;
  await p.handleMessage({ data: { type: "retire" } });
  assert.deepEqual(sent, [{ type: "retired" }]);
});

test("a retired worklet ignores every other message", async () => {
  const p = new Processor();
  p.retire();
  sent.length = 0;
  await p.handleMessage({ data: { type: "listening" } });
  assert.equal(p.egressListening, false);
  assert.deepEqual(sent, []);
});
