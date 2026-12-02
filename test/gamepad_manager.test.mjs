// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * gamepad_manager.test.mjs — the web gamepad boundary, under node, against
 * the real Rust core (dist/gamepad, built by scripts/build-web-subsystems.sh)
 * and a fake Gamepad API (web_fakes.mjs).
 *
 * The contract is the native subsystem's, and so is the code: the manager
 * reads the Gamepad API and drives rumble, and the Rust core does the rest
 * (rust/clockwork-gamepad src/web.rs, whose own tests cover it case by case,
 * the naming of a pad from a browser's id among them). Here it is checked
 * from the page's side: pads are enabled by default and a muted one is
 * followed but not heard, a devices payload is what the core encodes, a
 * button or axis change is one event and a no-change poll is none, a pad
 * that leaves lets go of what it held, and rumble reaches the actuator the
 * handle names. The Gamepad API is faked; the core is not.
 */
import { test } from "node:test";
import { testIf } from "./engine_boot.mjs";
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

import { GamepadManager } from "../js/lib/gamepad_manager.js";
import * as oscFast from "../js/lib/osc_fast.js";
import { clockworkSys } from "../js/lib/clockwork_sys.js";
import { FakeGamepads, fakeGamepad } from "./web_fakes.mjs";

const here = path.dirname(fileURLToPath(import.meta.url));
const wasmPath = path.join(here, "..", "dist", "wasm", "clockwork_gamepad_bg.wasm");
const maybe = testIf(fs.existsSync(wasmPath), "the gamepad wasm module");
const wasm = () => fs.readFileSync(wasmPath);

const decode = (bytes) => oscFast.decodePacket(bytes);
const encode = (address, args) => oscFast.copyEncoded(oscFast.encodeMessage(address, args));

// A manager over a fake with one standard pad connected. Polling is by hand
// (poll()), so no interval runs under the test.
async function booted() {
  const api = new FakeGamepads();
  const pad = fakeGamepad(0, "Xbox Wireless Controller (Vendor: 045e)");
  api.connect(pad);
  let now = 1000;
  const m = new GamepadManager({
    getGamepads: () => api.getGamepads(),
    events: api.events,
    wasm: wasm(),
    now: () => now,
    pollIntervalMs: 1e9,   // the test polls
  });
  await m.init();
  return { m, api, pad, tick: (ms) => { now += ms; } };
}

maybe("a pad's handle is its product's name, the same address as natively", async () => {
  const { m } = await booted();   // "Xbox Wireless Controller (Vendor: 045e)"
  assert.equal(m.deviceRows()[0][0], "xbox_wireless_controller");
  m.dispose();
});

maybe("with no pad connected it only looks now and then; a pad makes it read fast, and its leaving slows it again", async () => {
  const api = new FakeGamepads();
  const m = new GamepadManager({ getGamepads: () => api.getGamepads(), events: api.events, wasm: wasm(), pollIntervalMs: 8, idlePollIntervalMs: 250 });
  await m.init();
  assert.equal(m._timerEvery, 250, "polled fast with nothing to read");
  api.connect(fakeGamepad(0, "Xbox Wireless Controller (Vendor: 045e)"));
  assert.equal(m._timerEvery, 8, "a connected pad was not read at the fast rate");
  api.disconnect(0);
  assert.equal(m._timerEvery, 250, "still polling fast after the pad left");
  m.dispose();
  assert.equal(m._timer, null);
});

maybe("devices are listed in the native wire form, enabled by default", async () => {
  const { m } = await booted();
  // asked as a client asks, with the verb: the answer is for whoever asked
  const replies = [];
  assert.equal(m.verb(encode(clockworkSys("gamepad/devices/list"), []), (osc) => replies.push(decode(osc))), null);
  assert.equal(replies.length, 1);
  const reply = replies[0];
  assert.equal(reply[0], clockworkSys("gamepad/devices.reply"));
  assert.equal(reply[1], 1);
  assert.equal(typeof reply[2], "string");
  assert.equal(reply[3], 1);
  m.dispose();
});

maybe("a press is one button event; holding it is none; a release is one more", async () => {
  const { m, pad } = await booted();
  const events = [];
  m.onEvent((osc) => events.push(decode(osc)));
  const [handle] = m.deviceRows()[0];

  m.poll();
  assert.deepEqual(events, [], "an idle pad produced an event");

  pad.buttons[0].pressed = true; pad.buttons[0].value = 1;
  m.poll();
  m.poll();
  assert.equal(events.length, 1, "a held button was reported more than once");
  assert.equal(events[0][0], clockworkSys("gamepad/in/button"));
  assert.equal(events[0][1], handle);
  assert.equal(typeof events[0][2], "string");   // the canonical name
  assert.equal(events[0][3], 1);
  // ...value, the edge (1: this is the press), then the moment it was seen as a trailing timetag.
  assert.equal(events[0].length, 7);
  assert.equal(events[0][5], 1, "the press says it is a press");
  assert.equal(typeof events[0][6], "number");

  pad.buttons[0].pressed = false; pad.buttons[0].value = 0;
  m.poll();
  assert.equal(events.length, 2);
  assert.equal(events[1][3], 0);
  assert.equal(events[1][5], -1, "the release says it is a release");

  // a trigger sweeping below the press threshold of its own (the browser says pressed or not): a change, not an edge
  pad.buttons[7].value = 0.25;
  m.poll();
  assert.equal(events.length, 3);
  assert.deepEqual([events[2][3], events[2][5]], [0, 0], "a value moving with the button not pressed is a change");
  m.dispose();
});

maybe("an axis move is one event, and the deadzone swallows a twitch", async () => {
  const { m, pad } = await booted();
  const events = [];
  m.onEvent((osc) => events.push(decode(osc)));

  pad.axes[0] = 0.01;   // inside any sane deadzone
  m.poll();
  assert.deepEqual(events, [], "a twitch inside the deadzone was reported");

  pad.axes[0] = 0.8;
  m.poll();
  assert.equal(events.length, 1);
  assert.equal(events[0][0], clockworkSys("gamepad/in/axis"));
  assert.ok(Math.abs(events[0][3] - 0.8) < 0.05, `axis value ${events[0][3]}`);
  m.dispose();
});

maybe("a muted pad is diffed but not heard, and the mute shows in the devices push", async () => {
  const { m, pad } = await booted();
  const events = [];
  const pushes = [];
  m.onEvent((osc) => events.push(decode(osc)));
  m.onDevices((osc) => pushes.push(decode(osc)));
  const [handle] = m.deviceRows()[0];

  m.verb(encode(clockworkSys("gamepad/enable"), [handle, 0]));
  assert.equal(pushes.length, 1);
  assert.equal(pushes[0][0], clockworkSys("gamepad/devices"));
  assert.equal(pushes[0][3], 0);

  pad.buttons[0].pressed = true; pad.buttons[0].value = 1;
  m.poll();
  assert.deepEqual(events, [], "a muted pad was heard");

  // Unmuting does not replay what happened while muted: the diff ran.
  m.verb(encode(clockworkSys("gamepad/enable"), [handle, 1]));
  m.poll();
  assert.deepEqual(events, []);
  pad.buttons[0].pressed = false; pad.buttons[0].value = 0;
  m.poll();
  assert.equal(events.length, 1);
  m.dispose();
});

maybe("'*' mutes every pad and the ones that connect later", async () => {
  const { m, api } = await booted();
  m.verb(encode(clockworkSys("gamepad/enable"), ["*", 0]));
  api.connect(fakeGamepad(1, "Second Pad"));
  assert.deepEqual(m.deviceRows().map((r) => r[1]), [false, false]);
  m.dispose();
});

maybe("connect and disconnect push the devices list, once each", async () => {
  const { m, api } = await booted();
  const pushes = [];
  m.onDevices((osc) => pushes.push(decode(osc)));

  api.connect(fakeGamepad(1, "Second Pad"));
  assert.equal(pushes.length, 1);
  assert.equal(pushes[0][1], 2);

  // A transient event that changes nothing is not a push.
  api.events.dispatchEvent(new Event("gamepadconnected"));
  assert.equal(pushes.length, 1);

  api.disconnect(1);
  assert.equal(pushes.length, 2);
  assert.equal(pushes[1][1], 1);

  // A refresh is a request for the list: always a push.
  m.verb(encode(clockworkSys("gamepad/refresh"), []));
  assert.equal(pushes.length, 3);
  m.dispose();
});

maybe("a pad unplugged with a button held releases it before the devices say it has gone", async () => {
  const { m, api, pad } = await booted();
  const said = [];
  m.onEvent((osc) => said.push(decode(osc)));
  m.onDevices((osc) => said.push(decode(osc)));
  const [handle] = m.deviceRows()[0];
  pad.buttons[0].pressed = true; pad.buttons[0].value = 1;
  pad.axes[2] = 1;
  m.poll();
  said.length = 0;

  api.disconnect(0);
  assert.equal(said.length, 3, JSON.stringify(said));
  // the button comes up: not pressed, at nothing, and said to be the release
  assert.deepEqual(said[0].slice(0, 6), [clockworkSys("gamepad/in/button"), handle, "south", 0, 0, -1]);
  // the stick returns to its centre
  assert.deepEqual(said[1].slice(0, 4), [clockworkSys("gamepad/in/axis"), handle, "right_x", 0]);
  assert.deepEqual(said[2], [clockworkSys("gamepad/devices"), 0]);
  m.dispose();
});

maybe("two pads with one name get distinct handles, the native way", async () => {
  const { m, api } = await booted();
  api.connect(fakeGamepad(1, "Xbox Wireless Controller (Vendor: 045e)"));
  const handles = m.deviceRows().map((r) => r[0]);
  assert.equal(handles.length, 2);
  assert.notEqual(handles[0], handles[1]);
  assert.ok(handles[1].endsWith("_2"), handles[1]);
  m.dispose();
});

maybe("rumble reaches the actuator the handle names, and is renewed past the 5 s cap", async () => {
  const { m, pad, api, tick } = await booted();
  const other = fakeGamepad(1, "Other Pad");
  api.connect(other);
  const [handle] = m.deviceRows()[0];

  assert.equal(m.verb(encode(clockworkSys("gamepad/out/rumble"), [handle, 0.5, 0.25, 0])), null);
  assert.equal(pad.vibrationActuator.effects.length, 1);
  assert.deepEqual(pad.vibrationActuator.effects[0], {
    type: "dual-rumble", strongMagnitude: 0.5, weakMagnitude: 0.25, duration: 5000 });
  assert.equal(other.vibrationActuator.effects.length, 0, "the wrong pad rumbled");

  // "Until stop" outlives one effect: the poll loop re-issues it.
  tick(4600);
  m.poll();
  assert.equal(pad.vibrationActuator.effects.length, 2);

  m.verb(encode(clockworkSys("gamepad/out/rumble_stop"), ["*"]));
  assert.equal(pad.vibrationActuator.resets, 1);
  tick(5000);
  m.poll();
  assert.equal(pad.vibrationActuator.effects.length, 2, "a stopped rumble was renewed");

  // A bounded rumble ends itself.
  m.verb(encode(clockworkSys("gamepad/out/rumble"), ["*", 1, 1, 200]));
  assert.equal(pad.vibrationActuator.effects[2].duration, 200);
  assert.equal(other.vibrationActuator.effects.length, 1);
  tick(300);
  m.poll();
  assert.equal(pad.vibrationActuator.effects.length, 3);

  // refused in the words a native engine uses: a rumble that names no pad, and what is no verb
  assert.equal(m.verb(encode(clockworkSys("gamepad/out/rumble"), [])), "malformed");
  assert.equal(m.verb(encode(clockworkSys("gamepad/bogus"), [])), "unknown clockwork verb");
  m.dispose();
});
