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

// The frame count each clockwork_tick is given (ClockworkBlockTime +8, u64), for an engine that is up before the
// first process(): `times` is the currentTime each process() reads.
async function framesTicked(times, init = {}) {
  const p = new Processor();
  await p.handleMessage({ data: { type: "init", mode: "postMessage", ...init } });
  const memory = new WebAssembly.Memory({ initial: 1 }), frames = [];
  p.wasmMemory = memory;
  p.blockTimePtr = 64;
  p.wasmInstance = { exports: { clockwork_tick: (_, at) => { frames.push(Number(new BigUint64Array(memory.buffer, at + 8, 1)[0])); return 1; } } };
  p.isInitialized = true;
  try {
    for (const t of times) {
      globalThis.currentTime = t / 48000;
      assert.equal(p.process([], [[new Float32Array(128)]], {}), true, "the browser goes on calling process()");
    }
  } finally { globalThis.currentTime = 0; }
  return frames;
}

test("the engine is not given the first process() call's time, which WebKit leaves as it was when the worklet was made", async () => {
  // The context was running while the engine loaded: 402 ms of audio between the worklet's making and its first block
  // (Safari, 22 December 2026). Anchored on the old time, the clock was 402 ms ahead and took 3.4 s to settle.
  const made = 1664, now = made + 19296;
  assert.deepEqual(await framesTicked([made, now, now + 128, now + 256]), [now, now + 128, now + 256]);
});

test("an offline render's first block is rendered: its audio starts at frame 0", async () => {
  assert.deepEqual(await framesTicked([0, 128, 256], { offline: true }), [0, 128, 256]);
});
