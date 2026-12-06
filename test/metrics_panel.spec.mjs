// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/**
 * The panels <clockwork-metrics> draws for the client it is connected to.
 *
 * A client with the engine in the page (shared-memory and postMessage modes) has an AudioContext and a worklet, and
 * the AudioWorklet panel shows their state. A client in copies mode reads a host's engine, which has neither: the
 * panel's rows have no writer there, so the panel is not drawn (js/lib/metrics_schema.js, panelRows).
 */
import { test, expect, boot } from "./fixtures.mjs";

test("the AudioWorklet panel is drawn for an engine in the page, and not for a host's engine read through copies", async ({ page, clockworkConfig }) => {
  await boot(page);
  const r = await page.evaluate(async (config) => {
    await import("/js/lib/metrics_component.js");
    // The titles of the panels drawn for `client`, and the labels of their rows.
    const drawn = (client) => {
      const el = document.createElement("clockwork-metrics");
      document.body.appendChild(el);
      el.connect(client, { refreshRate: 1 });
      const text = (css) => [...el.querySelectorAll(css)].map((e) => e.textContent);
      const out = { titles: text(".ssm-title"), labels: text(".ssm-label") };
      el.disconnect();
      el.remove();
      return out;
    };
    const client = new window.Clockwork({ ...config });
    await client.init();
    const inPage = drawn(client);
    await client.destroy();
    // A client in copies mode. It is not started: the panels follow the client's mode, and no copy is fetched.
    const elsewhere = drawn(new window.Clockwork({ mode: "copies", copies: { fetch: async () => new ArrayBuffer(0) } }));

    // One element connected first to a client of one kind and then to the other draws the second one's panels.
    const el = document.createElement("clockwork-metrics");
    document.body.appendChild(el);
    el.buildFromSchema(window.Clockwork);   // the panels a page shows before any client exists
    const before = [...el.querySelectorAll(".ssm-title")].map((e) => e.textContent);
    el.connect(new window.Clockwork({ mode: "copies", copies: { fetch: async () => new ArrayBuffer(0) } }), { refreshRate: 1 });
    const after = [...el.querySelectorAll(".ssm-title")].map((e) => e.textContent);
    el.disconnect();
    el.remove();
    return { inPage, elsewhere, before, after };
  }, clockworkConfig);
  expect(r.inPage.titles).toContain("AudioWorklet");
  expect(r.inPage.labels).toEqual(expect.arrayContaining(["health", "glitches", "latency", "WASM errors"]));
  expect(r.elsewhere.titles).not.toContain("AudioWorklet");
  expect(r.elsewhere.titles).toEqual(expect.arrayContaining(["Audio", "Clock", "Engine"]));
  for (const label of ["health", "glitches", "latency", "WASM errors"]) expect(r.elsewhere.labels).not.toContain(label);
  expect(r.before).toContain("AudioWorklet");
  expect(r.after).not.toContain("AudioWorklet");
});
