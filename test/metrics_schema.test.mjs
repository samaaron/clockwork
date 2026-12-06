// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025-2026 Sam Aaron

/**
 * The metrics schema has two copies, and this is what keeps them equal.
 *
 *   node --test test/metrics_schema.test.mjs
 *
 * `js/lib/metrics_schema.js` is the source; `src/metrics_schema.h` is
 * generated from it by scripts/gen-metrics-schema-header.mjs and committed, so
 * a native GUI can read metric names and descriptions without shelling out to
 * node. Two files saying the same thing, one written by hand and one by a
 * script nothing obliges anyone to run.
 *
 * The failure is quiet by construction: a metric added or renumbered in the
 * JS shows up in the web UI immediately and in the native one never, or the
 * native one keeps reporting the previous occupant of a slot under the new
 * name. Removing a native stat renumbers everything after it.
 *
 * So the test is the regeneration itself: render from the JS source and
 * compare, byte for byte, with what is checked in. The fix it names is one
 * command.
 */

import { test } from "node:test";
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { dirname, join } from "node:path";

import { renderHeader, renderRust } from "../scripts/gen-metrics-schema-header.mjs";
import { METRICS_SCHEMA, rowPlatform, panelRows } from "../js/lib/metrics_schema.js";

const here = dirname(fileURLToPath(import.meta.url));
const headerPath = join(here, "..", "src", "metrics_schema.h");
const rustPath = join(here, "..", "rust", "clockwork-client", "src", "metrics_schema.rs");

test("the committed C++ header matches what the JS schema generates", () => {
  const onDisk = readFileSync(headerPath, "utf8");
  const fresh = renderHeader();
  assert.equal(
    onDisk,
    fresh,
    "src/metrics_schema.h is out of date with js/lib/metrics_schema.js — "
      + "run `npm run gen:metrics-header` and commit the result",
  );
});

test("the committed Rust module matches what the JS schema generates", () => {
  // The third copy, for a Rust host reading through clockwork-client. Same
  // failure mode as the header, same fix.
  const onDisk = readFileSync(rustPath, "utf8");
  const fresh = renderRust();
  assert.equal(
    onDisk,
    fresh,
    "rust/clockwork-client/src/metrics_schema.rs is out of date with "
      + "js/lib/metrics_schema.js — run `npm run gen:metrics-header` and commit the result",
  );
});

test("every schema key is a Rust identifier once capitalised", () => {
  // The Rust enum is named from the keys, so a key that is not an identifier
  // (a dash, a leading digit) would generate a module that does not compile —
  // caught here, in the schema's own test, rather than in a Rust build.
  for (const group of ["metrics", "nativeStats"]) {
    for (const key of Object.keys(METRICS_SCHEMA[group])) {
      assert.match(key, /^[a-z][A-Za-z0-9]*$/, `${group}.${key} is not a camelCase identifier`);
    }
  }
});

test("native stat slots are dense and start at zero", () => {
  // The slots are read BY INDEX out of a fixed-size region, so a hole or a
  // duplicate is not a tidiness question: index 3 means "the fourth u32 in
  // NATIVE_STATS", and two entries claiming it means one of them is reporting
  // the other's number under its own name.
  const stats = Object.entries(METRICS_SCHEMA.nativeStats);
  const indices = stats.map(([, d]) => d.index).sort((a, b) => a - b);
  assert.deepEqual(
    indices,
    indices.map((_, i) => i),
    `native stat indices must be 0..${indices.length - 1} with no gaps or `
      + `duplicates, got ${JSON.stringify(indices)}`,
  );
});

test("every metric declares a description and a type, and every measurement a unit", () => {
  // These are shown to a human in two UIs. A missing one is not a crash, it is
  // a blank cell that stays blank because nobody notices theirs is the one.
  //
  // A UNIT IS REQUIRED OF MEASUREMENTS, NOT OF STATES. `enum` metrics —
  // audioContextState, mode — report which of a few named things is currently
  // true, and there is no unit in which "suspended" is a quantity. Demanding
  // one would be answered by inventing a word like "state", which is a unit
  // column that means nothing and reads like one that does. A `flags` metric
  // is the same kind of thing with several true at once, and names its bits.
  for (const [group, entries] of Object.entries(METRICS_SCHEMA)) {
    if (group === "layout" || group === "composites") continue;
    for (const [name, def] of Object.entries(entries)) {
      assert.ok(def.description, `${group}.${name} has no description`);
      assert.ok(def.type, `${group}.${name} has no type`);
      if (def.type !== "enum" && def.type !== "flags") {
        assert.ok(def.unit, `${group}.${name} is a ${def.type} and has no unit`);
      }
    }
  }
});

test("one layout for every panel: a row shows where something writes what it reads", () => {
  // The web panel and a native one render the same layout (the native one
  // through the generated header); rowPlatform decides where each row is
  // shown, from the fields the row reads.
  const row = (...keys) => ({ label: keys.join("+"), cells: keys.map((key) => ({ key })) });
  assert.equal(rowPlatform(row("audioSampleRate")), "both");
  assert.equal(rowPlatform(row("cpuAvgCenti")), "native", "a native stat is the device layer's");
  assert.equal(rowPlatform(row("linkPeers")), "native", "a nativeOnly field has no web writer");
  assert.equal(rowPlatform(row("glitchCount")), "web", "a webOnly field has no native writer");
  assert.equal(rowPlatform({ label: "in", type: "bar", usedKey: "inBufferUsedBytes", peakKey: "inBufferPeakBytes" }), "both");
  assert.throws(() => rowPlatform(row("linkPeers", "glitchCount")), /native-only and web-only/);

  // Every row of the shipped layout resolves, and every panel shows somewhere.
  for (const panel of METRICS_SCHEMA.layout.panels) {
    const where = new Set(panel.rows.map((r) => rowPlatform(r)));
    assert.ok(where.size > 0, `panel '${panel.title}' has no rows`);
  }
});

test("a page that reads a host's engine draws only the rows every engine writes", () => {
  // <clockwork-metrics> draws the rows panelRows returns. A page with the engine in it (shared-memory and
  // postMessage modes) draws the rows a browser's engine writes. A page in copies mode reads a host's engine: that
  // engine has no AudioContext and no worklet, so nothing writes a web-only field, and the copies do not carry the
  // native stats.
  const panel = (title) => METRICS_SCHEMA.layout.panels.find((p) => p.title === title);
  const labels = (title, options) => panelRows(panel(title), METRICS_SCHEMA, options).map((r) => r.label);
  const elsewhere = { engineElsewhere: true };
  assert.deepEqual(labels("AudioWorklet"), ["health", "glitches", "latency", "WASM errors"]);
  assert.deepEqual(labels("AudioWorklet", elsewhere), [], "each of its rows reads a web-only field");
  assert.deepEqual(labels("Audio"), ["clockwork", "rate", "block", "channels"]);
  assert.deepEqual(labels("Audio", elsewhere), labels("Audio"), "every engine writes these");
  assert.deepEqual(labels("OSC In"), ["received", "bytes", "dropped", "corrupted"]);
  assert.deepEqual(labels("OSC In", elsewhere), ["received", "bytes", "corrupted"], "the page's worklet counts 'dropped'");
  assert.deepEqual(labels("Clock"), ["tempo", "beat", "phase", "playing"], "'peers' is a native panel's");
  assert.deepEqual(labels("Clock", elsewhere), ["tempo", "beat", "phase", "playing"]);
  assert.deepEqual(labels("Device"), [], "a native panel's");
  assert.deepEqual(labels("Device", elsewhere), []);
});
