#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
# Copyright (c) 2026 Sam Aaron
#
# build-web-subsystems.sh — the MIDI, gamepad and parameter cores for the
# browser's main thread.
#
# The worklet cannot own a MIDI port or a game controller: Web MIDI and the
# Gamepad API exist on the main thread and nowhere else. So on the web those
# two subsystems live in the client (js/lib/midi_manager.js,
# js/lib/gamepad_manager.js), which does the I/O, and drive the SAME Rust
# crates the native engine links — clockwork-midi and clockwork-gamepad,
# compiled here to wasm-bindgen modules — for everything that is not I/O:
# parsing, encoding, name normalisation, the diffing, the payloads. One core,
# two hosts, so the /clockwork/midi/* and /clockwork/gamepad/* contracts
# cannot drift between them. clockwork-params is here for the same reason: what
# a parameter's value means is one implementation, and a page calls it from the
# main thread (js/lib/params_manager.js).
#
# Output: dist/midi/, dist/gamepad/ and dist/params/ (the JS glue the managers
# import) and the *_bg.wasm files copied into dist/wasm/ beside the engine's module,
# which is where the client fetches wasm from (wasmBaseURL).
#
# Called by build-web.sh before the client is bundled; runnable on its own.
set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
DIST="$ROOT/dist"
TARGET=wasm32-unknown-unknown

# The wasm-bindgen CLI must be the exact version of the wasm-bindgen crate in
# Cargo.lock: the glue it writes and the ABI the crate compiled are one
# contract. A project-local install is looked for first, so the version can
# be pinned here without touching whatever else is on the box:
#
#     cargo install wasm-bindgen-cli --version <lock version> --locked \
#         --root rust/target/tools
#
# Looked for, in order: $WASM_BINDGEN (a path), the project-local install,
# $CLOCKWORK_TOOLS/bin (one install shared by every checkout of clockwork
# on the box — a second checkout should not need a second 20 MB build),
# ~/.cargo/bin, then PATH. Only one whose version matches the lock is taken.
WANT="$(awk '/^name = "wasm-bindgen"$/{getline; sub(/version = /,""); gsub(/"/,""); print}' "$ROOT/rust/Cargo.lock")"
CANDIDATES=("${WASM_BINDGEN:-}" "$ROOT/rust/target/tools/bin/wasm-bindgen")
[ -n "${CLOCKWORK_TOOLS:-}" ] && CANDIDATES+=("$CLOCKWORK_TOOLS/bin/wasm-bindgen")
CANDIDATES+=("${CARGO_HOME:-$HOME/.cargo}/bin/wasm-bindgen" "$(command -v wasm-bindgen || true)")
WASM_BINDGEN=""
for cand in "${CANDIDATES[@]}"; do
    [ -n "$cand" ] || continue
    [ -x "$cand" ] || continue
    have="$("$cand" --version | awk '{print $2}')"
    if [ "$have" = "$WANT" ]; then WASM_BINDGEN="$cand"; break; fi
    echo "  (skipping $cand: wasm-bindgen $have, Cargo.lock wants $WANT)"
done
if [ -z "$WASM_BINDGEN" ]; then
    echo "no wasm-bindgen $WANT found. Install one beside the build:" >&2
    echo "  cargo install wasm-bindgen-cli --version $WANT --locked --root rust/target/tools" >&2
    echo "(with a toolchain new enough for its dependencies — the nightly the" >&2
    echo " web build already needs is; rustup run nightly cargo install ...)" >&2
    exit 1
fi

# The same nightly toolchain build-web.sh compiles the engine with, reached
# the same way (see there for why not `cargo +nightly`). Its rust-lld looks
# for libLLVM.dylib one directory below where rustup puts it, so the
# toolchain's lib/ is offered to the dynamic loader as a fallback.
# The pinned nightly first (CLOCKWORK_RUST_NIGHTLY, the same pin build-web.sh
# uses), then a floating `nightly`. Asking rustup for a toolchain it does not
# have installs one — without the wasm32 target, and the build then dies on
# "can't find crate for `core`" — so only a toolchain that already has the
# target is taken.
if [ -z "${CARGO_NIGHTLY_BIN:-}" ] && command -v rustup >/dev/null; then
    for tc in "${CLOCKWORK_RUST_NIGHTLY:-nightly-2026-07-02}" nightly; do
        rustup toolchain list 2>/dev/null | grep -q "^$tc" || continue
        rustup target list --installed --toolchain "$tc" 2>/dev/null | grep -qx "$TARGET" || continue
        cargo_path="$(rustup which --toolchain "$tc" cargo 2>/dev/null)" || continue
        # On Windows (Git's bash) rustup answers with a Windows path, C:\...\bin\cargo.exe. Put on PATH as it is, bash
        # splits it at the drive's colon, `cargo` is then rustup's proxy for the default toolchain, which has no
        # wasm32 target, and the build dies on "can't find crate for `core`". cygpath gives the POSIX form,
        # /c/.../bin/cargo.exe, before dirname, which doesn't split at backslashes.
        if command -v cygpath >/dev/null; then cargo_path="$(cygpath -u "$cargo_path")"; fi
        CARGO_NIGHTLY_BIN="$(dirname "$cargo_path")" && break
    done
fi
if [ -n "${CARGO_NIGHTLY_BIN:-}" ] && [ -x "$CARGO_NIGHTLY_BIN/cargo" ]; then
    PATH="$CARGO_NIGHTLY_BIN:$PATH"
    export DYLD_FALLBACK_LIBRARY_PATH="$(dirname "$CARGO_NIGHTLY_BIN")/lib${DYLD_FALLBACK_LIBRARY_PATH:+:$DYLD_FALLBACK_LIBRARY_PATH}"
else
    echo "no nightly Rust toolchain found. Run: rustup toolchain install nightly" >&2
    exit 1
fi

echo "building the main-thread subsystems for $TARGET..."
( cd "$ROOT/rust" && cargo build --release --target "$TARGET" -p clockwork-midi -p clockwork-gamepad -p clockwork-params )

mkdir -p "$DIST/wasm"
for crate in midi gamepad params; do
    WASM="$ROOT/rust/target/$TARGET/release/clockwork_${crate}.wasm"
    [ -f "$WASM" ] || { echo "missing $WASM" >&2; exit 1; }
    "$WASM_BINDGEN" --target web --out-dir "$DIST/$crate" --out-name "clockwork_${crate}" "$WASM"
    # Beside the engine's module: the client fetches every wasm from one place.
    cp "$DIST/$crate/clockwork_${crate}_bg.wasm" "$DIST/wasm/"
    echo "  -> dist/$crate/ and dist/wasm/clockwork_${crate}_bg.wasm ($(du -h "$DIST/wasm/clockwork_${crate}_bg.wasm" | cut -f1))"
done
