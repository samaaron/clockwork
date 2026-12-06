// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/**
 * getMetrics() reports every metric the schema names.
 *
 * The schema (js/lib/metrics_schema.js) is where a metric is declared, and
 * the reader (js/lib/metrics_reader.js) is where getMetrics() is built, by
 * hand. A metric in the schema and not the reader is a panel row that reads
 * undefined; one in the reader and not the schema is a value no client can
 * ask for.
 */
import { test, expect, boot } from "./fixtures.mjs";

test("getMetrics() has a key for every metric the schema declares, and none it does not", async ({ page, clockworkConfig }) => {
  await boot(page);
  const r = await page.evaluate(async (config) => {
    const cw = new window.Clockwork({ ...config });
    await cw.init();
    const metrics = cw.getMetrics();
    const schema = window.Clockwork.getMetricsSchema();
    await cw.destroy();
    // The ring levels are reported as one object per ring (used, peak and
    // capacity together) rather than as their raw words.
    const inRingObjects = new Set([
      "inBufferUsedBytes", "outBufferUsedBytes", "nrtOutBufferUsedBytes",
      "inBufferPeakBytes", "outBufferPeakBytes", "nrtOutBufferPeakBytes",
      "inBufferCapacity", "outBufferCapacity", "nrtOutBufferCapacity",
    ]);
    const ringObjects = new Set(["inBufferUsed", "outBufferUsed", "nrtOutBufferUsed"]);
    const declared = Object.keys(schema.metrics).filter((k) => !inRingObjects.has(k));
    const reported = Object.keys(metrics).filter((k) => !ringObjects.has(k));
    return {
      missing: declared.filter((k) => !reported.includes(k)),
      undeclared: reported.filter((k) => !declared.includes(k)),
    };
  }, clockworkConfig);
  expect(r.missing, "schema metrics getMetrics() does not report").toEqual([]);
  expect(r.undeclared, "getMetrics() keys the schema does not declare").toEqual([]);
});

/*
 * oscOutMessagesSent and oscOutBytesSent count the messages sent to the engine. Each is counted where it is written
 * to the engine's ring: by the channel that writes the ring in shared-memory mode (js/lib/osc_channel.js), and by
 * clockwork_client_send in the worklet in postMessage mode. Nothing else counts it, so no mode counts a message twice.
 */
test("the messages a page sends are counted once in the engine's metrics", async ({ page, clockworkConfig }) => {
  await boot(page);
  const r = await page.evaluate(async (config) => {
    const cw = new window.Clockwork({ ...config });
    await cw.init();
    const sync = (id) => {
      const out = new Uint8Array(16 + 4 + 4);   // "/clockwork/sync" padded to 16, ",i\0\0", the int
      const text = (s, at) => { for (let i = 0; i < s.length; i++) out[at + i] = s.charCodeAt(i); };
      text("/clockwork/sync", 0);
      text(",i", 16);
      new DataView(out.buffer).setInt32(20, id, false);
      return out;
    };
    let answered = 0;
    cw.on("in", (m) => { if (m[0] === "/clockwork/synced" && m[1] >= 5000) answered++; });
    const settled = async (read) => {   // the value once it has stayed the same for 300 ms
      let last = read(), since = performance.now();
      const deadline = performance.now() + 5000;
      while (performance.now() - since < 300 && performance.now() < deadline) {
        await new Promise((res) => setTimeout(res, 20));
        const now = read();
        if (now !== last) { last = now; since = performance.now(); }
      }
      return last;
    };
    const sent = () => cw.getMetrics().oscOutMessagesSent, bytes = () => cw.getMetrics().oscOutBytesSent;
    const before = await settled(sent), bytesBefore = bytes();
    const count = 40;
    for (let i = 0; i < count; i++) cw.sendOSC(sync(5000 + i));
    const deadline = performance.now() + 5000;
    while (answered < count && performance.now() < deadline) await new Promise((res) => setTimeout(res, 20));
    const after = await settled(sent), bytesAfter = bytes();
    await cw.destroy();
    return { count, answered, sent: after - before, bytes: bytesAfter - bytesBefore, each: sync(0).length };
  }, clockworkConfig);
  expect(r.answered, "the engine answered every message").toBe(r.count);
  // Anything else the client sends meanwhile is counted too, so the count can be a little over.
  expect(r.sent, "each message counted").toBeGreaterThanOrEqual(r.count);
  expect(r.sent, "and none counted twice").toBeLessThan(r.count * 1.5);
  expect(r.bytes, "the bytes of each").toBeGreaterThanOrEqual(r.count * r.each);
  expect(r.bytes, "and none twice").toBeLessThan(r.count * r.each * 1.5);
});
