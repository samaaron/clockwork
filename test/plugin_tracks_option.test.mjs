// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//
// CLOCKWORK_PLUGIN_TRACKS: the engine's side of plugin tracks (TrackControl,
// which starts the bridge and relays to it) in a tree that hosts no plugins
// and builds no bridge. It is what a Rust program asks for through
// clockwork-sys's `plugin-tracks` feature: that tree is configured with
// CLOCKWORK_RUST=OFF, which cannot link the bridge, so CLOCKWORK_PLUGINS is
// off in it and the bridge comes from a build of its own.
//
// Each case configures the tree as rust/clockwork-sys/build.rs does and reads
// what the `clockwork` library would be compiled from. Nothing is built, but
// the configure looks for what the device layer links: on Linux, ALSA's
// headers (libasound2-dev), which CI's js and web jobs install for this file.
import { test } from "node:test";
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { existsSync, mkdtempSync, readFileSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";

const root = join(dirname(fileURLToPath(import.meta.url)), "..");
// What clockwork-sys always passes (build.rs, configure()).
const AS_CLOCKWORK_SYS = ["-DCLOCKWORK_RUST=OFF", "-DCLOCKWORK_STANDALONE=OFF", "-DBUILD_TESTS=OFF", "-DCLOCKWORK_PLUGINS=OFF", "-DCLOCKWORK_NIF=OFF"];

// The tree configured with `options`: every translation unit as { file, command }, or null where the generator
// writes no compile_commands.json (Visual Studio's).
function configured(options) {
  const dir = mkdtempSync(join(tmpdir(), "clockwork-tracks-option-"));
  try {
    execFileSync("cmake", ["-S", root, "-B", dir, "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON", ...AS_CLOCKWORK_SYS, ...options], { encoding: "utf8", stdio: "pipe" });
    const file = join(dir, "compile_commands.json");
    if (!existsSync(file)) return null;
    return JSON.parse(readFileSync(file, "utf8")).map((u) => ({ file: u.file, command: u.command ?? u.arguments.join(" ") }));
  } finally {
    rmSync(dir, { recursive: true, force: true });
  }
}
const unit = (units, name) => units.find((u) => u.file.replaceAll("\\", "/").endsWith(`/${name}`));

test("CLOCKWORK_PLUGIN_TRACKS gives the engine its side of tracks, with no plugin host and no bridge", (t) => {
  const units = configured(["-DCLOCKWORK_PLUGIN_TRACKS=ON"]);
  if (!units) return t.skip("this generator writes no compile_commands.json");
  const control = unit(units, "native/TrackControl.cpp");
  assert.ok(control, "TrackControl.cpp is not compiled into the engine");
  // The engine wires the verbs in under this define (ClockworkEngine.cpp), and a host's own C++ sees it too.
  assert.match(control.command, /CLOCKWORK_HAS_PLUGIN_TRACKS=1/);
  assert.match(unit(units, "native/ClockworkEngine.cpp").command, /CLOCKWORK_HAS_PLUGIN_TRACKS=1/);
  // What the bridge is called is the engine's to know: it looks for it by name.
  assert.match(control.command, /CLOCKWORK_PLUGIN_BRIDGE_NAME=/);
  // Hosting stays out: the plugin host, the adapters and the bridge are CLOCKWORK_PLUGINS'.
  for (const hosting of ["plugin_host.cpp", "plugin_track.cpp", "plugin_clap.cpp", "plugin_vst3.cpp", "native/PluginBridgeMain.cpp"]) {
    assert.equal(unit(units, hosting), undefined, `${hosting} is compiled in a tree that hosts no plugins`);
  }
});

test("the bridge's name reaches the engine when only its side of tracks is built", (t) => {
  const units = configured(["-DCLOCKWORK_PLUGIN_TRACKS=ON", "-DCLOCKWORK_PLUGIN_BRIDGE_NAME=test-bridge"]);
  if (!units) return t.skip("this generator writes no compile_commands.json");
  assert.match(unit(units, "native/TrackControl.cpp").command, /CLOCKWORK_PLUGIN_BRIDGE_NAME=\\?"test-bridge/);
});

test("without CLOCKWORK_PLUGIN_TRACKS, a tree that hosts no plugins has no tracks at all", (t) => {
  const units = configured(["-DCLOCKWORK_PLUGIN_TRACKS=OFF"]);
  if (!units) return t.skip("this generator writes no compile_commands.json");
  assert.equal(unit(units, "native/TrackControl.cpp"), undefined);
  assert.doesNotMatch(unit(units, "native/ClockworkEngine.cpp").command, /CLOCKWORK_HAS_PLUGIN_TRACKS/);
});

test("CLOCKWORK_PLUGIN_TRACKS without the device layer is refused, and says why", () => {
  assert.throws(() => configured(["-DCLOCKWORK_PLUGIN_TRACKS=ON", "-DCLOCKWORK_DEVICE=OFF", "-DCLOCKWORK_MIDI=OFF", "-DCLOCKWORK_GAMEPAD=OFF", "-DCLOCKWORK_OSC=OFF"]),
                /CLOCKWORK_PLUGIN_TRACKS=ON needs CLOCKWORK_DEVICE=ON/);
});
