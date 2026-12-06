// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/**
 * A guest's counters reach a page in both web modes.
 *
 * The guest sets a counter in the engine with DspHost::metric (the dummy guest does it when sent /dummy/metric
 * ,ii <slot> <value>). The counters are the last words of the engine's metrics, so they come to the page as the
 * metrics do: read in place in shared-memory mode, in the worklet's snapshot in postMessage mode. getMetrics()
 * reports each under the name the guest's declaration gives its slot (docs/BOUNDARY.md).
 */
import { test, expect, boot } from "./fixtures.mjs";

test("getMetrics() reports a counter the guest set in the engine, under its declared name", async ({ page, clockworkConfig }) => {
  await boot(page);
  const r = await page.evaluate(async (config) => {
    const cw = new window.Clockwork({ ...config, guestMetrics: { things: { slot: 5, type: "u32", description: "things the guest counts" } } });
    await cw.init();
    const atBoot = cw.getMetrics().things;
    cw.send("/dummy/metric", 5, 77);
    const deadline = performance.now() + 5000;
    while (cw.getMetrics().things !== 77 && performance.now() < deadline) await new Promise((res) => setTimeout(res, 20));
    const after = cw.getMetrics().things;
    await cw.destroy();
    return { atBoot, after };
  }, clockworkConfig);
  expect(r.atBoot).toBe(0);
  expect(r.after).toBe(77);
});
