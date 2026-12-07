// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
// A channel's reading of the engine's clock never goes back. In postMessage
// mode the reading is the audio thread's last word carried on by the page's
// own clock, and the next word can land behind that: the reading holds.
import { test } from "node:test";
import assert from "node:assert/strict";
import { OscChannel } from "../js/lib/osc_channel.js";

test("postMessage: now() never goes back, whatever the audio thread's next word says", () => {
  let t = 1000;
  const realNow = performance.now;
  performance.now = () => t;
  try {
    const port = {};
    const ch = OscChannel.createPostMessage({ port });
    assert.equal(ch.now(), 0);                                  // nothing heard yet
    port.onmessage({ data: { type: "clock", ntp: 100.0 } });
    t = 1010;
    const a = ch.now();
    assert.ok(Math.abs(a - 100.010) < 1e-9, `carried on by the page's clock: ${a}`);
    port.onmessage({ data: { type: "clock", ntp: 100.005 } }); // the word lands behind the reading
    const b = ch.now();
    assert.ok(b >= a, `went back: ${a} -> ${b}`);
    t = 1020;
    const c = ch.now();
    assert.ok(c >= b, `went back: ${b} -> ${c}`);
    assert.ok(c > a, "and moves on");
  } finally {
    performance.now = realNow;
  }
});

// A reply carries the engine's time when it wrote it (the start of that block). The audio thread renders blocks
// faster than the page's clock runs when it is catching up, so a reply can carry a time past the last word carried
// on. The page gives the channel each reply's time before it hands the reply over (Clockwork's onReply), so a
// listener that reads now() as a reply arrives never reads a time before the reply's.
test("postMessage: now() is never behind the time of a reply the page has handed over", () => {
  let t = 1000;
  const realNow = performance.now;
  performance.now = () => t;
  try {
    const port = {};
    const ch = OscChannel.createPostMessage({ port });
    ch.replyTime(100.5);
    assert.equal(ch.now(), 0, "a reply's time before the audio thread's first word starts no clock");
    port.onmessage({ data: { type: "clock", ntp: 100.0 } });
    t = 1001;                                                   // 1 ms on the page; the engine is 3 blocks on
    ch.replyTime(100.008);
    const a = ch.now();
    assert.ok(Math.abs(a - 100.008) < 1e-9, `the reply's time: ${a}`);
    t = 1003;
    const b = ch.now();
    assert.ok(Math.abs(b - 100.010) < 1e-9, `carried on from the reply's time by the page's clock: ${b}`);
    ch.replyTime(100.004);                                      // a reply from an earlier block changes nothing
    assert.equal(ch.now(), b);
    t = 1200;                                                   // no word since: the engine has stopped, and so has the clock
    const c = ch.now();
    assert.ok(Math.abs(c - 100.108) < 1e-9, `no further than a word is carried: ${c}`);
  } finally {
    performance.now = realNow;
  }
});
