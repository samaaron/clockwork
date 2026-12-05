#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
# Copyright (c) 2026 Sam Aaron
#
# Builds the sandbox module: the core, its Rust crates and the guest, compiled
# by Emscripten to one WebAssembly module and translated to C by wasm2c
# (CMakeLists.txt, CLOCKWORK_SANDBOX_MODULE). A native build compiles that C
# into the clockwork_sandboxed library (src/sandbox): configure it with
# -DCLOCKWORK_SANDBOX_DIR=<the folder this script prints on its last line>.
# The folder holds everything the native build needs, so it can be copied to
# a machine with no Emscripten, WABT or Rust.
#
#   scripts/build-sandbox-module.sh [build dir]     default: build/sandbox-module
#
# Needs emcc on the PATH (source <emsdk>/emsdk_env.sh), the nightly Rust the
# web build uses (scripts/build-web.sh), node, and a C++ compiler for this
# machine: CMake builds wasm2c from the WABT pin in external/fetch-wabt.cmake.
#
# The guest is Clockwork's dummy unless CLOCKWORK_DSP names another, as for
# scripts/build-web.sh. A guest outside this tree is given the same way too
# (CLOCKWORK_DSP_DIR, CLOCKWORK_RUST_WORKSPACE, CLOCKWORK_RUST_PACKAGE,
# CLOCKWORK_RUST_LIB_NAME).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${1:-$ROOT/build/sandbox-module}"

command -v emcc >/dev/null || {
    echo "emcc not found. Run: source <emsdk>/emsdk_env.sh" >&2; exit 1; }

# Each of these is a CACHE variable. Unset here must clear it in the build
# dir, or a build that set it once would keep it for the next.
GUEST_ARGS=()
for var in CLOCKWORK_DSP_DIR CLOCKWORK_RUST_WORKSPACE CLOCKWORK_RUST_PACKAGE CLOCKWORK_RUST_LIB_NAME; do
    if [ -n "${!var:-}" ]; then GUEST_ARGS+=("-D$var=${!var}"); else GUEST_ARGS+=("-U$var"); fi
done

mkdir -p "$(dirname "$BUILD_DIR")"
emcc --version | head -1
# CLOCKWORK_WEB_KEEP_NAMES keeps the functions' names in the module, so the
# generated C has them too and a trap's stack or a profile can be read.
emcmake cmake -B "$BUILD_DIR" -S "$ROOT" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCLOCKWORK_DSP="${CLOCKWORK_DSP:-dummy}" \
    -DCLOCKWORK_SCHEDULER=ON \
    -DCLOCKWORK_SANDBOX_MODULE=ON \
    -DCLOCKWORK_WEB_KEEP_NAMES=ON \
    ${CLOCKWORK_RUST_NIGHTLY:+-DCLOCKWORK_RUST_NIGHTLY="$CLOCKWORK_RUST_NIGHTLY"} \
    "${GUEST_ARGS[@]}" \
    > "$BUILD_DIR.configure.log" 2>&1 || { cat "$BUILD_DIR.configure.log"; exit 1; }
cmake --build "$BUILD_DIR" --parallel

[ -f "$BUILD_DIR/sandbox/clockwork_module.h" ] || {
    echo "the build wrote no $BUILD_DIR/sandbox/clockwork_module.h" >&2; exit 1; }
echo "$BUILD_DIR/sandbox"
