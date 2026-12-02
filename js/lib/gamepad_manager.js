// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025-2026 Sam Aaron
// GamepadManager — the web gamepad boundary (main thread). It does the two
// things only a page can: it reads the Gamepad API (navigator.getGamepads()),
// and it drives a pad's vibration actuator. Everything else is the Rust core's
// (rust/clockwork-gamepad, compiled to wasm: WebPads), the same code a native
// host runs: which pads there are and what each is called, the deadzone,
// quantisation and press hysteresis, whether a button event is a press, a
// release or a change, what a pad lets go of when it leaves, which pads are
// muted, what each verb a client sends comes to, and the bytes of every
// /clockwork/gamepad/* packet. So on each look this tells the core every pad
// the browser lists, as it is; a verb it hands the core as it came; and
// either way it sends on the packets the core hands back.
//
// The Gamepad API is poll-only and main-thread only, so this runs alongside
// the Clockwork JS, not in the AudioWorklet. Polling uses setInterval, not
// requestAnimationFrame: rAF throttles in background tabs, which would mute a
// controller the moment the tab loses focus — wrong for a music engine. The
// core tells only what changed, so the poll cadence never shows up on the
// wire.
//
// The Gamepad API is INJECTABLE (`getGamepads`, `events`): a test hands in a
// fake with the same shape, and the whole manager runs under node against
// the real wasm core. The default asks the browser.

import { perfMsToTimetag } from "./timetag.js";
import init, { gamepad_out_decode, WebPads } from "../../dist/gamepad/clockwork_gamepad.js";

export class GamepadManager {
  /**
   * @param {object} [options]
   * @param {number} [options.pollIntervalMs=8] how often a connected pad is read
   * @param {number} [options.idlePollIntervalMs=250] how often to look for one while none is connected
   * @param {number} [options.rumbleRefreshMs=4500] how often an active "until
   *   stopped" (or > 5 s) rumble is re-issued — the Gamepad API caps a single
   *   effect at 5 s, so the poll loop renews it just before expiry to match
   *   the native until-stop semantics.
   * @param {() => (Gamepad|null)[]} [options.getGamepads] defaults to
   *   navigator.getGamepads().
   * @param {EventTarget} [options.events] where gamepadconnected /
   *   gamepaddisconnected fire; defaults to window.
   * @param {string|URL|Uint8Array} [options.wasm] where the core's wasm is,
   *   or its bytes; defaults to beside the glue module.
   * @param {() => number} [options.now] performance.now, injectable.
   */
  constructor(options = {}) {
    this._pollIntervalMs = options.pollIntervalMs ?? 8;
    this._idlePollIntervalMs = options.idlePollIntervalMs ?? 250;
    this._rumbleRefreshMs = options.rumbleRefreshMs ?? 4500;
    this._getGamepads = options.getGamepads
      ?? (() => {
        if (typeof navigator === "undefined" || !navigator.getGamepads)
          throw new Error("Gamepad API unavailable");
        return navigator.getGamepads();
      });
    this._events = options.events ?? (typeof window !== "undefined" ? window : null);
    this._wasm = options.wasm;
    this._now = options.now ?? (() => performance.now());

    this._timer = null;
    this._timerEvery = null; // the interval the timer runs at now (_pace)
    this._running = false;
    this._core = null; // the pads, in the Rust core (WebPads): made by init()
    this._readings = new Map(); // Gamepad.index -> the arrays a pad's readings are copied into, reused every look
    this._rumbles = new Map(); // Gamepad.index -> a rumble that outlives one effect (_rumble, _renewRumbles)
    this._onEvent = null; // (Uint8Array osc) => void  — /clockwork/gamepad/in/* OSC packet
    this._onDevices = null; // (Uint8Array osc) => void  — /clockwork/gamepad/devices push
    this._onChange = () => this.poll();
  }

  // Load the wasm core and start polling. Browsers only surface a pad after a
  // user gesture (typically the first button press), so an empty initial list
  // is normal; connect/disconnect events + polling pick pads up as they appear.
  async init() {
    await init(this._wasm !== undefined ? { module_or_path: this._wasm } : undefined);
    this._core = new WebPads();
    this._events?.addEventListener("gamepadconnected", this._onChange);
    this._events?.addEventListener("gamepaddisconnected", this._onChange);
    this._running = true;
    this.poll();
    return this;
  }

  // How often to look: every pollIntervalMs while a pad is connected, to read
  // its buttons and sticks, and only every idlePollIntervalMs while none is,
  // to notice one arriving where a browser fires no gamepadconnected (the
  // event itself is still heard at once). A host that turns gamepads on for
  // everyone does not run a 125 Hz timer on the main thread of every page
  // that has no pad.
  _pace() {
    if (!this._running) return;
    const every = this._core.is_empty() ? this._idlePollIntervalMs : this._pollIntervalMs;
    if (every === this._timerEvery) return;
    if (this._timer) clearInterval(this._timer);
    this._timerEvery = every;
    this._timer = setInterval(() => this.poll(), every);
  }

  dispose() {
    this._running = false;
    if (this._timer) clearInterval(this._timer);
    this._timer = null;
    this._timerEvery = null;
    this._events?.removeEventListener("gamepadconnected", this._onChange);
    this._events?.removeEventListener("gamepaddisconnected", this._onChange);
    this._readings.clear();
    this._rumbles.clear();
    this._core?.free();
    this._core = null;
  }

  // A /clockwork/gamepad/in/* packet, as bytes: a button or an axis that changed.
  onEvent(cb) { this._onEvent = cb; }
  // A /clockwork/gamepad/devices push, as bytes: on a connect, disconnect or
  // enable change.
  onDevices(cb) { this._onDevices = cb; }

  // ── Devices ──────────────────────────────────────────────────────────────

  // [[handle, enabled], ...] in the order the pads arrived.
  deviceRows() {
    const flat = this._core.rows();
    const rows = [];
    for (let i = 0; i < flat.length; i += 2) rows.push([flat[i], flat[i + 1]]);
    return rows;
  }

  // ── Verbs ────────────────────────────────────────────────────────────────

  // A verb a client sent ("/clockwork/gamepad/…", its OSC bytes). What it
  // comes to is the core's to say, by the reader and the rule a native engine
  // uses (WebPads.verb), so a page takes and refuses what a native host does.
  // This only sends on what comes back: the devices to whoever asked for
  // those, an answer to `reply`, a rumble to the pad's actuator. Returns why
  // the verb was refused, in the words every host uses, or null when it was
  // taken.
  verb(oscBytes, reply) {
    // Looked at first, so the pads are the ones the browser lists now: a
    // handle names the pad that has it, never one that left its slot.
    const pads = this._look();
    const refused = this._send(this._core.verb(oscBytes), reply, pads);
    this._pace();
    return refused;
  }

  // One poll: what changed since the last one, sent on. Runs on the interval
  // and on the browser's connect and disconnect events; callable by hand,
  // which is how a test drives it.
  poll() {
    this._renewRumbles(this._look());
    this._pace();
  }

  // One look at the browser's pads: each one there is told to the core as it
  // is now, a pad the look does not find has left, and what the core has to
  // say of it all is sent on. Returns the browser's list.
  _look() {
    const pads = this._getGamepads();
    // The moment the look was made, on every event it finds (see
    // MidiManager): as close to when a change happened as the API gets.
    const when = perfMsToTimetag(this._now());
    for (const pad of pads) {
      if (!pad) continue;
      const { buttons, axes } = pad;
      const r = this._readingsFor(pad.index, buttons.length, axes.length);
      for (let i = 0; i < buttons.length; i++) {
        r.pressed[i] = buttons[i].pressed ? 1 : 0;
        r.values[i] = buttons[i].value;
      }
      for (let i = 0; i < axes.length; i++) r.axes[i] = axes[i];
      this._core.pad(pad.index, String(pad.id), pad.mapping === "standard", r.pressed, r.values, r.axes, when);
    }
    for (const index of this._readings.keys()) {
      if (!pads[index]) this._readings.delete(index);
    }
    this._send(this._core.end(when));
    return pads;
  }

  // The arrays one pad's readings cross to the core in: made once for the
  // pad in a slot and reused, so polling does not churn the GC.
  _readingsFor(index, buttons, axes) {
    let r = this._readings.get(index);
    if (!r || r.pressed.length !== buttons || r.axes.length !== axes) {
      r = { pressed: new Uint8Array(buttons), values: new Float64Array(buttons), axes: new Float64Array(axes) };
      this._readings.set(index, r);
    }
    return r;
  }

  // What the core has to send, one packet after another (WebPads): a byte for
  // each one's kind, its length in four bytes, low byte first, then its
  // bytes. An event (0) and the devices (1) go to whoever asked for the
  // kind; an answer (2) to `reply`, who asked; a verb for a pad's actuator
  // (3) to the pads the browser lists, `pads`. A refusal (4) is its reason
  // as text, and is what comes back; null when nothing was refused.
  _send(framed, reply, pads) {
    if (!framed) return null;
    const view = new DataView(framed.buffer, framed.byteOffset, framed.byteLength);
    let refused = null;
    for (let at = 0; at < framed.length;) {
      const kind = framed[at];
      const length = view.getUint32(at + 1, true);
      const packet = framed.slice(at + 5, at + 5 + length);
      at += 5 + length;
      if (kind === 0) this._onEvent?.(packet);
      else if (kind === 1) this._onDevices?.(packet);
      else if (kind === 2) reply?.(packet);
      else if (kind === 3) this._rumble(packet, pads);
      else refused = new TextDecoder().decode(packet);
    }
    return refused;
  }

  // ── Rumble ───────────────────────────────────────────────────────────────

  // Drive rumble from a /clockwork/gamepad/out/* OSC packet (rumble /
  // rumble_stop), on the pads the browser lists now (`pads`, from the look
  // the verb began with). Best-effort: pads without a vibrationActuator are
  // skipped. The spec caps a single effect at 5 s, so a rumble outliving the
  // cap (durationMs <= 0 = "until stop", or any longer duration) is renewed
  // from the poll loop — matching the native until-stop semantics.
  _rumble(oscBytes, pads) {
    const cmd = gamepad_out_decode(oscBytes);
    if (!cmd) return;
    const [verb, target] = cmd;
    for (const index of this._core.named(target)) {
      const actuator = pads[index]?.vibrationActuator;
      if (!actuator) continue;
      if (verb === "rumble") {
        const [, , strong, weak, durationMs] = cmd;
        const now = this._now();
        actuator.playEffect("dual-rumble", {
          strongMagnitude: strong,
          weakMagnitude: weak,
          duration: durationMs > 0 ? Math.min(durationMs, 5000) : 5000,
        });
        this._rumbles.set(index, {
          handle: this._core.handle(index),
          strong,
          weak,
          until: durationMs > 0 ? now + durationMs : Infinity,
          nextPlay: now + this._rumbleRefreshMs,
        });
      } else if (verb === "rumble_stop") {
        if (actuator.reset) actuator.reset();
        this._rumbles.delete(index);
      }
    }
  }

  // Renew each long-running rumble before the API's 5 s effect ceiling cuts
  // it off. Called after every look, with the browser's list from it.
  _renewRumbles(pads) {
    for (const [index, r] of this._rumbles) {
      const pad = pads[index];
      const now = this._now();
      // The pad has left, its slot is another pad's now, or its time is up
      // (the last effect, of what was left of its time, ends itself).
      if (!pad || this._core.handle(index) !== r.handle || now >= r.until) {
        this._rumbles.delete(index);
        continue;
      }
      if (now < r.nextPlay) continue;
      pad.vibrationActuator?.playEffect("dual-rumble", {
        strongMagnitude: r.strong,
        weakMagnitude: r.weak,
        duration: Math.min(r.until - now, 5000),
      });
      r.nextPlay = now + this._rumbleRefreshMs;
    }
  }
}
