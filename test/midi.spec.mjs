// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * MIDI and gamepad in a browser, end to end.
 *
 * The worklet has no thread to answer /clockwork/midi/ or /clockwork/gamepad/
 * on and no device to answer them with: Web MIDI and the Gamepad API exist on
 * the main thread only. So the audio thread forwards every such verb back to
 * the client that sent it, wrapped in a bundle carrying the call's time, and
 * the client's front (js/lib/host_front.js) answers it there through the
 * same Rust cores the native engine links. This is the whole loop, in a real
 * browser, on both transports: client -> ingress -> worklet -> egress ->
 * front -> device, and device -> front -> client.
 *
 * The devices are fakes (web_fakes.mjs, injected before the page loads and
 * installed over navigator.requestMIDIAccess / navigator.getGamepads), so the
 * bytes a port was sent and the timestamp they were sent with can be read
 * back. Everything between the client and the fake is real.
 */
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { test, expect, boot } from "./fixtures.mjs";

const here = path.dirname(fileURLToPath(import.meta.url));
// The fakes as a classic script: the same file the node suites import, with
// its `export` keywords dropped, so both kinds of test see one fake.
const fakes = fs.readFileSync(path.join(here, "web_fakes.mjs"), "utf8").replace(/^export /gm, "");

const install = `
  window.__fakeMidi = {
    kbd: new FakeMidiInput("Fake Keys"),
    synth: new FakeMidiOutput("Fake Synth"),
  };
  window.__fakeMidi.access = new FakeMidiAccess({
    inputs: [window.__fakeMidi.kbd], outputs: [window.__fakeMidi.synth] });
  Object.defineProperty(navigator, "requestMIDIAccess", {
    configurable: true, value: async () => window.__fakeMidi.access });

  window.__fakePads = new FakeGamepads();
  window.__fakePads.events = window;   // where the manager listens
  window.__fakePads.pad = fakeGamepad(0, "Fake Pad");
  window.__fakePads.connect(window.__fakePads.pad);
  Object.defineProperty(navigator, "getGamepads", {
    configurable: true, value: () => window.__fakePads.getGamepads() });
`;

test.beforeEach(async ({ page }) => {
  await page.addInitScript(fakes + "\n" + install);
});

// Boot a client with the subsystems on, collect every inbound message, and
// run `body` against it. Runs in the page.
const IN_PAGE_HARNESS = `
  window.__harness = async (config, body) => {
    // A manager option that is a function cannot cross page.evaluate; a
    // test that needs one names a window global holding it instead.
    const midi = typeof config.midi === "string" ? window[config.midi] : (config.midi ?? true);
    const clockwork = new window.Clockwork({ ...config, midi, gamepad: config.gamepad ?? true });
    const inbound = [];
    clockwork.on("in", (msg) => inbound.push(msg));
    const waitFor = (address, ms = 4000) => new Promise((resolve) => {
      const t0 = performance.now();
      const look = () => {
        const hit = inbound.find((m) => m[0] === address);
        if (hit) return resolve(hit);
        if (performance.now() - t0 > ms) return resolve(null);
        setTimeout(look, 10);
      };
      look();
    });
    const until = (pred, ms = 4000) => new Promise((resolve) => {
      const t0 = performance.now();
      const look = () => {
        if (pred()) return resolve(true);
        if (performance.now() - t0 > ms) return resolve(false);
        setTimeout(look, 10);
      };
      look();
    });
    await clockwork.init();
    try { return await body({ clockwork, inbound, waitFor, until }); }
    finally { await clockwork.shutdown(); }
  };
`;

async function run(page, config, body) {
  await boot(page);
  await page.evaluate(IN_PAGE_HARNESS);
  return page.evaluate(([cfg, src]) => window.__harness(cfg, eval(`(${src})`)), [config, body.toString()]);
}

test("the host lists the MIDI ports, on either transport", async ({ page, clockworkConfig }) => {
  const r = await run(page, clockworkConfig, async ({ clockwork, waitFor }) => {
    clockwork.send("/clockwork/midi/ports/list");
    return await waitFor("/clockwork/midi/ports.reply");
  });
  expect(r, "no /clockwork/midi/ports.reply came back").not.toBeNull();
  // <nIn> [name enabled]* <nOut> [name enabled]*: the fake's ports, closed.
  expect(r.slice(1)).toEqual([1, "fake_keys", 0, 1, "fake_synth", 0]);
});

test("a note sent now reaches the port now", async ({ page, clockworkConfig }) => {
  const r = await run(page, clockworkConfig, async ({ clockwork, until }) => {
    clockwork.send("/clockwork/midi/out/enable", "fake_synth", 1);
    clockwork.send("/clockwork/midi/out/note_on", "fake_synth", 1, 60, 100);
    const got = await until(() => window.__fakeMidi.synth.sent.length === 1);
    return { got, sent: window.__fakeMidi.synth.sent };
  });
  expect(r.got, "the note never reached the port").toBe(true);
  expect(r.sent[0].bytes).toEqual([0x90, 60, 100]);
  expect(r.sent[0].timestamp).toBeUndefined();
});

// Schedules a note-on for `leadS` seconds from now (a negative lead is a moment that has passed), waits for it at the
// port, and returns it with the engine's counts: the timed messages it has fired more than a block after their time
// (engineSchedulerLates) and the longest such delay. Returns the source of a function for run().
//
// The counts are read after the engine's block count has changed twice. On the postMessage transport getMetrics()
// returns the last snapshot the worklet posted, about every 150 ms, and the snapshot at hand when the note arrives
// can be from before the note fired.
const scheduledNote = (leadS) => `async ({ clockwork, until }) => {
  clockwork.send("/clockwork/midi/out/enable", "*", 1);
  const dueNtp = window.Clockwork.osc.ntpNow() + ${leadS};
  const duePerfMs = performance.now() + ${leadS} * 1000;
  const inner = window.Clockwork.osc.encodeMessage("/clockwork/midi/out/note_on", ["fake_synth", 1, 64, 90]);
  clockwork.send("/clockwork/schedule", { type: "double", value: dueNtp }, { type: "blob", value: inner });
  const got = await until(() => window.__fakeMidi.synth.sent.length === 1, 6000);
  const blocks = () => clockwork.getMetrics().engineProcessCount;
  for (let changes = 0; changes < 2; changes++) {
    const seen = blocks();
    await until(() => blocks() > seen, 3000);
  }
  const metrics = clockwork.getMetrics();
  return { got, sent: window.__fakeMidi.synth.sent, sentAt: window.__fakeMidi.synth.sentAt, duePerfMs,
           lates: metrics.engineSchedulerLates, maxLateMs: metrics.engineSchedulerMaxLateMs };
}`;

test("a scheduled note reaches the port at its moment, stamped with it", async ({ page, clockworkConfig }) => {
  // The contract the whole hop exists for. The scheduler fires the note on
  // the audio thread at the block that holds its time; the forward carries
  // that time to the front; the front hands the browser the bytes AND the
  // time, and the browser holds the note until then.
  // The engine's clock is render time, as native's is (clock/TimeSource.h):
  // not the time the audio is heard, which only some devices report.
  const leadS = 2;
  const r = await run(page, clockworkConfig, scheduledNote(leadS));
  expect(r.got, "the scheduled note never reached the port").toBe(true);
  expect(r.sent[0].bytes).toEqual([0x90, 64, 90]);
  const { timestamp } = r.sent[0];
  expect(timestamp, "the send carried no timestamp: the time was lost on the hop").toBeDefined();
  // Stamped with the moment it was scheduled for.
  expect(Math.abs(timestamp - r.duePerfMs), `stamped ${timestamp - r.duePerfMs} ms off`).toBeLessThan(30);
  // Fired at the block that holds that moment. The engine counts a timed message as late when it fires more than a
  // block after its time, and it counted none. The next test shows that it counts this note when it is late.
  //
  // The page's clock is not used for this, because the time at which the note reaches the port depends on the
  // machine. On Linux, where Chromium's fake sink has a 10 ms buffer, the note has reached the port 10.3 ms before
  // its moment. On a busy macOS machine it has reached the port up to 535 ms after it.
  expect(r.lates, `the engine fired ${r.lates} timed message(s) late, by ${r.maxLateMs} ms at most`).toBe(0);
  // Held by the scheduler until then. A note forwarded when it was scheduled would reach the port the whole lead
  // before its moment. A busy machine only makes the page's reading later, so it cannot break this bound.
  expect(timestamp - r.sentAt[0], `the note reached the port ${timestamp - r.sentAt[0]} ms before its moment`).toBeLessThan(leadS * 500);
});

test("a scheduled note whose moment has passed is sent on arrival, and the engine counts it late", async ({ page, clockworkConfig }) => {
  // The moment was 0.3 s ago when the note was scheduled, so the scheduler fires it in the first block after it
  // arrives: at least 0.3 s late by the engine's clock, and later still on a busy machine. The engine counts in
  // whole milliseconds, and 250 leaves room for the two clock readings that make the moment.
  const r = await run(page, clockworkConfig, scheduledNote(-0.3));
  expect(r.got, "the late note never reached the port").toBe(true);
  expect(r.sent[0].bytes).toEqual([0x90, 64, 90]);
  expect(r.lates, "the engine did not count the note as late").toBe(1);
  expect(r.maxLateMs, `the engine measured ${r.maxLateMs} ms`).toBeGreaterThanOrEqual(250);
  // The front still stamps it with its moment, which the browser sends at once because it has passed.
  expect(Math.abs(r.sent[0].timestamp - r.duePerfMs), `stamped ${r.sent[0].timestamp - r.duePerfMs} ms off`).toBeLessThan(30);
  expect(r.sentAt[0]).toBeGreaterThan(r.sent[0].timestamp);
});

test("a scheduled note that names its own moment is sent at that moment", async ({ page, clockworkConfig }) => {
  // A send's trailing timetag is the message's own time and wins over the
  // time it was scheduled for, as it does natively (MidiControl::handleOutVerb).
  const r = await run(page, clockworkConfig, async ({ clockwork, until }) => {
    clockwork.send("/clockwork/midi/out/enable", "*", 1);
    const now = window.Clockwork.osc.ntpNow();
    const ownPerfMs = performance.now() + 600;
    const inner = window.Clockwork.osc.encodeMessage("/clockwork/midi/out/note_on",
      ["fake_synth", 1, 65, 80, { type: "timetag", value: now + 0.6 }]);
    clockwork.send("/clockwork/schedule", { type: "double", value: now + 0.3 }, { type: "blob", value: inner });
    const got = await until(() => window.__fakeMidi.synth.sent.length === 1, 3000);
    return { got, sent: window.__fakeMidi.synth.sent, ownPerfMs };
  });
  expect(r.got, "the scheduled note never reached the port").toBe(true);
  expect(r.sent[0].bytes).toEqual([0x90, 65, 80]);
  const { timestamp } = r.sent[0];
  expect(Math.abs(timestamp - r.ownPerfMs), `stamped ${timestamp - r.ownPerfMs} ms from its own moment`).toBeLessThan(30);
});

test("a note the guest sends itself reaches the port stamped with its moment", async ({ page, clockworkConfig }) => {
  // The self-directed guest's path: never through ingress, never through
  // the scheduler. The dummy opens a sink through DspHost and sends from
  // dsp_process with its own time; the engine's sink endpoint on the web is
  // the host, so the bytes come out over the egress with that time, and the
  // front hands them to the port — which it opens on demand, since no
  // client enabled it — with the moment as the timestamp.
  const r = await run(page, clockworkConfig, async ({ clockwork, waitFor, until }) => {
    clockwork.send("/dummy/sink/open", "fake_synth", { type: "int", value: 1 }, { type: "int", value: 0 });
    const opened = await waitFor("/dummy/sink/opened");
    const sink = opened?.[1] ?? 0;
    const duePerfMs = performance.now() + 300;
    clockwork.send("/dummy/sink/send", { type: "int", value: sink },
      { type: "blob", value: Uint8Array.from([0x90, 0x3c, 0x64]) }, { type: "int", value: 300 });
    const got = await until(() => window.__fakeMidi.synth.sent.length === 1, 3000);
    // The audio path's own latency, for the budget below: a headless runner's
    // output latency is nothing like a machine with an interface, and the gap
    // this test measures is mostly made of it.
    let audio = null;
    try { audio = clockwork.getSystemReport()?.audio ?? null; } catch { /* report unavailable */ }
    return { sink, got, sent: window.__fakeMidi.synth.sent, sentAt: window.__fakeMidi.synth.sentAt, duePerfMs, audio };
  });
  expect(r.sink, "the guest's sink did not open").toBeGreaterThan(0);
  expect(r.got, "the guest's note never reached the port").toBe(true);
  expect(r.sent[0].bytes).toEqual([0x90, 0x3c, 0x64]);
  const { timestamp } = r.sent[0];
  expect(timestamp, "the send carried no timestamp: the time was lost on the hop").toBeDefined();
  // The guest dated it from its block's start, and the browser is handed that
  // moment ON THE OUTPUT TIMELINE — so the gap between the two is the audio
  // path's own latency, plus a block or so of placement. Derived from what the
  // browser reports rather than named as a constant, because a constant here
  // measures the machine's output buffer and nothing else: a flat limit fails
  // on any box whose buffer exceeds it and passes on any box below it. The
  // offset sits just under the latency sum (within half a block on the SAB
  // path), so the budget is that sum plus four blocks, which is also tighter
  // than a flat limit on a low-latency interface.
  // Web Audio reports both latencies in SECONDS.
  const audio = r.audio ?? {};
  const latencyMs = ((audio.baseLatency ?? 0) + (audio.outputLatency ?? 0)) * 1000;
  const blockMs = audio.sampleRate ? (128 / audio.sampleRate) * 1000 : 128 / 48;
  const budgetMs = latencyMs + 4 * blockMs;
  console.log(
    `[stamp-budget] off=${(timestamp - r.duePerfMs).toFixed(3)}ms budget=${budgetMs.toFixed(2)}ms ` +
      `baseLatency=${audio.baseLatency}s outputLatency=${audio.outputLatency}s ` +
      `latencySum=${latencyMs.toFixed(2)}ms block=${blockMs.toFixed(2)}ms ` +
      `rate=${audio.sampleRate}Hz`,
  );
  expect(
    Math.abs(timestamp - r.duePerfMs),
    `stamped ${timestamp - r.duePerfMs} ms off, against a budget of ${budgetMs.toFixed(2)} ms ` +
      `(baseLatency ${audio.baseLatency}s + outputLatency ${audio.outputLatency}s ` +
      `= ${latencyMs.toFixed(2)} ms, plus 4 blocks of ${blockMs.toFixed(2)} ms). ` +
      `An offset ABOVE the latency sum is the interesting failure: it means the stamp ` +
      `left the output timeline. Latencies of 0 or null mean the browser would not ` +
      `report them, and the budget is then 4 blocks, which will fail loudly.`,
  ).toBeLessThan(budgetMs);
  expect(r.sentAt[0], "the send was made after its moment, not held to it").toBeLessThan(timestamp);
});

test("what the keyboard plays reaches the client once subscribed, and the guest that asked", async ({ page, clockworkConfig }) => {
  // The event goes INTO the engine from the main thread, carrying the moment
  // it arrived, and one audio-thread route sends it out to the subscribed
  // client and hands it to the guest — the same route a native port's event
  // takes, so neither can tell which host produced it. The dummy guest asks
  // for events (DspInfo::wants_events) and reports the last one it heard.
  const r = await run(page, clockworkConfig, async ({ clockwork, waitFor, inbound }) => {
    clockwork.send("/clockwork/midi/in/enable", "fake_keys", 1);
    clockwork.send("/clockwork/midi/notify/subscribe", 41);
    const ack = await waitFor("/clockwork/midi/notify/subscribe.reply");
    const playedAt = performance.now();
    window.__fakeMidi.kbd.receive([0x90, 62, 80], playedAt);
    const note = await waitFor("/clockwork/midi/in/note_on");
    clockwork.send("/dummy/events/get");
    const heard = await waitFor("/dummy/events");
    return { ack, note, heard, inbound, playedAt, timeOrigin: performance.timeOrigin };
  });
  expect(r.ack, "the subscribe was not acked").not.toBeNull();
  expect(r.ack[1]).toBe(41);
  expect(r.note, "the note never reached the client").not.toBeNull();
  expect(r.note.slice(0, 5)).toEqual(["/clockwork/midi/in/note_on", "fake_keys", 1, 62, 80]);
  // The trailing timetag is the moment it was played, in NTP seconds.
  const arrivedUnixMs = (r.note[5] - 2208988800) * 1000;
  expect(Math.abs(arrivedUnixMs - (r.timeOrigin + r.playedAt))).toBeLessThan(2);
  // The guest heard it too.
  expect(r.heard, "the guest was never asked").not.toBeNull();
  expect(r.heard[1]).toBe("/clockwork/midi/in/note_on");
  expect(r.heard[2]).toBeGreaterThanOrEqual(1);
  // The forwarded verbs themselves never surface as inbound: the front took them.
  expect(r.inbound.map((m) => m[0])).not.toContain("/clockwork/midi/in/enable");
});

test("an event is not heard by a client that did not subscribe", async ({ page, clockworkConfig }) => {
  const r = await run(page, clockworkConfig, async ({ clockwork, waitFor, until, inbound }) => {
    clockwork.send("/clockwork/midi/in/enable", "fake_keys", 1);
    // The enable is a round trip through the worklet; play once it has opened the port.
    await until(() => clockwork.midi?.portLists().ins.some((r) => r[1]));
    window.__fakeMidi.kbd.receive([0x90, 62, 80]);
    // The guest hears it regardless: subscription is a client's business.
    await new Promise((res) => setTimeout(res, 200));
    clockwork.send("/dummy/events/get");
    const heard = await waitFor("/dummy/events");
    return { heard, addresses: inbound.map((m) => m[0]) };
  });
  expect(r.addresses).not.toContain("/clockwork/midi/in/note_on");
  expect(r.heard[1]).toBe("/clockwork/midi/in/note_on");
});

test("a gamepad press reaches the client, and rumble reaches the pad", async ({ page, clockworkConfig }) => {
  const r = await run(page, clockworkConfig, async ({ clockwork, waitFor, until }) => {
    clockwork.send("/clockwork/gamepad/notify/subscribe", 52);
    const devices = await waitFor("/clockwork/gamepad/devices.reply");
    const handle = devices?.[2];
    const pad = window.__fakePads.pad;
    pad.buttons[0].pressed = true; pad.buttons[0].value = 1;
    const press = await waitFor("/clockwork/gamepad/in/button");
    clockwork.send("/dummy/events/get");
    const heard = await waitFor("/dummy/events");
    clockwork.send("/clockwork/gamepad/out/rumble", handle, 1.0, 0.5, 200);
    const rumbled = await until(() => pad.vibrationActuator.effects.length === 1);
    return { devices, handle, press, heard, rumbled, effect: pad.vibrationActuator.effects[0] ?? null };
  });
  expect(r.devices, "no devices reply").not.toBeNull();
  expect(r.press, "the press never reached the client").not.toBeNull();
  expect(r.press[1]).toBe(r.handle);
  expect(r.press[3]).toBe(1);
  expect(r.press[5], "the press did not say it is a press").toBe(1);   // the edge
  expect(r.press.length, "the press carried no timetag").toBe(7);       // pad, button, pressed, value, edge, when
  expect(r.heard[1], "the guest did not hear the press").toBe("/clockwork/gamepad/in/button");
  expect(r.rumbled, "rumble never reached the pad").toBe(true);
  expect(r.effect.strongMagnitude).toBe(1);
  expect(r.effect.duration).toBe(200);
});

// engineSubsystems (js/lib/metrics_schema.js) is what a page reads to know
// what this engine has before it offers the user something. In a browser MIDI
// and game controller input are the page's own, so their bits are there
// exactly when the client brought the subsystem up.
test("the metrics say MIDI and game controller input are there when the page has them, and not when it has not", async ({ page, clockworkConfig }) => {
  const read = async ({ clockwork }) => {
    const bits = window.Clockwork.getMetricsSchema().metrics.engineSubsystems.bits;
    const word = clockwork.getMetrics().engineSubsystems;
    const has = (name) => (word & (1 << bits.indexOf(name))) !== 0;
    return { midi: has("midi"), gamepad: has("gamepad"), scheduler: has("scheduler"),
             midiUp: clockwork.midi !== null, gamepadUp: clockwork.gamepad !== null };
  };
  const on = await run(page, clockworkConfig, read);
  expect(on.midiUp && on.gamepadUp, "the fakes did not bring MIDI and the gamepad up").toBe(true);
  expect(on).toMatchObject({ midi: true, gamepad: true, scheduler: true });

  const off = await run(page, { ...clockworkConfig, midi: false, gamepad: false }, read);
  expect(off).toMatchObject({ midi: false, gamepad: false, scheduler: true, midiUp: false, gamepadUp: false });
});

test("with MIDI off, a MIDI verb is refused by name; an unknown verb always is", async ({ page, clockworkConfig }) => {
  const r = await run(page, { ...clockworkConfig, midi: false, gamepad: false }, async ({ clockwork, waitFor, inbound }) => {
    clockwork.send("/clockwork/midi/ports/list");
    const first = await waitFor("/clockwork/error");
    clockwork.send("/clockwork/no/such/verb");
    const errors = () => inbound.filter((m) => m[0] === "/clockwork/error");
    await new Promise((res) => { const look = () => errors().length >= 2 ? res() : setTimeout(look, 10); look(); });
    return errors();
  });
  expect(r[0][1]).toBe("/clockwork/midi/ports/list");
  expect(r[0][2]).toContain("midi: true");
  expect(r[1][1]).toBe("/clockwork/no/such/verb");
  expect(r[1][2]).toBe("unknown clockwork verb");
});

test("ping is still answered on the audio thread, not by the host", async ({ page, clockworkConfig }) => {
  // Liveness does not move to the main thread with the rest: a front that
  // has gone away must not take ping with it.
  const r = await run(page, clockworkConfig, async ({ clockwork, waitFor }) => {
    clockwork.send("/clockwork/ping", 9);
    return await waitFor("/clockwork/pong");
  });
  expect(r).toEqual(["/clockwork/pong", 9]);
});

test("the guest's own time runs true across several sends", async ({ page, clockworkConfig }) => {
  // What the single-stamp case above cannot ask.
  //
  // Comparing ONE browser stamp against ONE client-side prediction compares two
  // clocks with a constant offset between them — the audio path's output
  // latency — so it can only pass by carrying a tolerance big enough to swallow
  // a quantity the test does not control. That tolerance is a property of the
  // machine (its output buffer), not of clockwork, and passing or failing it
  // says nothing about whether the guest's time is carried faithfully.
  //
  // Several sends at known offsets answer it properly. Fit stamp = a + b*asked:
  //
  //   b (slope)      the guest's time base running at the right RATE. A sample
  //                  rate confusion (44.1 for 48) is an 8% error here.
  //   residuals      each message placed where it was asked for, independent of
  //                  the others: rounding, block quantisation, a message taking
  //                  a different path.
  //   a (intercept)  the constant offset — which IS the output latency. Not a
  //                  nuisance to be tolerated but a number to be read.
  //
  // Slope and residuals carry no latency term at all, so a runner with a 42 ms
  // buffer and a laptop with 8 ms must produce the same answer.
  const r = await run(page, clockworkConfig, async ({ clockwork, waitFor, until }) => {
    clockwork.send("/dummy/sink/open", "fake_synth", { type: "int", value: 1 }, { type: "int", value: 0 });
    const opened = await waitFor("/dummy/sink/opened");
    const sink = opened?.[1] ?? 0;
    const delays = [100, 300, 500, 700, 900];
    const t0 = performance.now();
    // A distinct note per delay, so a stamp is matched to its request by WHAT
    // was sent rather than by the order it came back in — a reordering fault
    // then shows up as a failure instead of being absorbed silently.
    delays.forEach((ms, i) => {
      clockwork.send("/dummy/sink/send", { type: "int", value: sink },
        { type: "blob", value: Uint8Array.from([0x90, 0x40 + i, 0x64]) },
        { type: "int", value: ms });
    });
    const got = await until(() => window.__fakeMidi.synth.sent.length === delays.length, 6000);
    let audio = null;
    try { audio = clockwork.getSystemReport()?.audio ?? null; } catch { /* report unavailable */ }
    return { got, delays, t0, sent: window.__fakeMidi.synth.sent,
             sentAt: window.__fakeMidi.synth.sentAt, audio };
  });
  expect(r.got, `only ${r.sent.length} of ${r.delays.length} notes reached the port`).toBe(true);

  // Pair each request with its own stamp, by note number.
  const pts = r.delays.map((asked, i) => {
    const at = r.sent.findIndex((s) => s.bytes[1] === 0x40 + i);
    expect(at, `the note for +${asked} ms never arrived`).toBeGreaterThanOrEqual(0);
    expect(r.sent[at].timestamp, `+${asked} ms carried no timestamp: the time was lost on the hop`).toBeDefined();
    // Handed over EARLY for the browser to hold — asserted for every point,
    // not just the first.
    expect(r.sentAt[at], `+${asked} ms was sent at its moment, not before it`).toBeLessThan(r.sent[at].timestamp);
    return { asked, got: r.sent[at].timestamp - r.t0 };
  });

  // Least squares through the five points.
  const n = pts.length;
  const sx = pts.reduce((a, p) => a + p.asked, 0);
  const sy = pts.reduce((a, p) => a + p.got, 0);
  const sxx = pts.reduce((a, p) => a + p.asked * p.asked, 0);
  const sxy = pts.reduce((a, p) => a + p.asked * p.got, 0);
  const slope = (n * sxy - sx * sy) / (n * sxx - sx * sx);
  const intercept = (sy - slope * sx) / n;
  const residuals = pts.map((p) => p.got - (intercept + slope * p.asked));
  const worst = Math.max(...residuals.map(Math.abs));

  const audio = r.audio ?? {};
  const latencyMs = ((audio.baseLatency ?? 0) + (audio.outputLatency ?? 0)) * 1000;
  const blockMs = audio.sampleRate ? (128 / audio.sampleRate) * 1000 : 128 / 48;
  console.log(
    `[time-fit] slope=${slope.toFixed(5)} intercept=${intercept.toFixed(2)}ms ` +
      `worstResidual=${worst.toFixed(2)}ms residuals=[${residuals.map((v) => v.toFixed(2)).join(", ")}] ` +
      `latencySum=${latencyMs.toFixed(2)}ms block=${blockMs.toFixed(2)}ms rate=${audio.sampleRate}Hz`,
  );

  // The bound, from the noise rather than from optimism. Residuals of a few
  // ms (block quantisation on one transport) over an 800 ms span make the
  // slope uncertain by about 1% (2 x residual / span), so the bound is 3%:
  // above that noise floor and far below the thing worth catching, since
  // mistaking 44.1 kHz for 48 is an 8% error.
  expect(slope, `time ran at ${(slope * 100).toFixed(2)}% of rate; residuals [${residuals.map((v) => v.toFixed(2))}]`)
    .toBeGreaterThan(0.97);
  expect(slope).toBeLessThan(1.03);

  // A generous bound: the [time-fit] line above prints the residuals every
  // run, and a tighter bound needs numbers behind it.
  expect(worst, `worst residual ${worst.toFixed(2)} ms, residuals [${residuals.map((v) => v.toFixed(2))}]`)
    .toBeLessThan(4 * blockMs);
});

test("a platform whose Web MIDI backend refuses still boots, without MIDI", async ({ page, clockworkConfig }) => {
  // Headless Linux says exactly this (InvalidStateError) to requestMIDIAccess.
  await page.addInitScript(() => {
    window.__refusingMidi = { requestAccess: () => Promise.reject(new DOMException("Platform dependent initialization failed", "InvalidStateError")) };
  });
  const r = await run(page, { ...clockworkConfig, midi: "__refusingMidi" }, async ({ clockwork, waitFor }) => {
    clockwork.send("/clockwork/gamepad/devices/list");
    const gamepadReply = await waitFor("/clockwork/gamepad/devices.reply");
    return {
      midi: clockwork.midi !== null,
      midiError: String(clockwork.midiError),
      gamepad: clockwork.gamepad !== null,
      gamepadListed: gamepadReply !== null,
    };
  });
  expect(r.midi, "MIDI must be absent, not half-up").toBe(false);
  expect(r.midiError).toContain("Platform dependent initialization failed");
  expect(r.gamepad, "the gamepad subsystem is unaffected").toBe(true);
  expect(r.gamepadListed, "the engine is up and answering").toBe(true);
});
