/* SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
 * Copyright (c) 2026 Sam Aaron
 *
 * WASI imports shared by every wasm2c module in the process.
 *
 * wasm2c names an import's C function after the imported module and symbol
 * (w2c_wasi__snapshot__preview1_fd_write), not after the module that imports
 * it. Two Emscripten modules linked into one binary (Clockwork's, and for
 * example Sonic Pi's mruby module) therefore import the same C functions,
 * and the binary can define each of them only once. sandbox_imports.c defines
 * the four that every Emscripten module imports: clock_time_get, fd_write,
 * fd_close and fd_seek.
 *
 * Each module passes a separate instance of the struct below to these functions.
 * The struct holds the memory to read and write and the callback for stdout
 * and stderr output. A module with more WASI imports defines those itself
 * and uses the same struct.
 */
#ifndef CLOCKWORK_SANDBOX_IMPORTS_H
#define CLOCKWORK_SANDBOX_IMPORTS_H

#include <stddef.h>
#include <stdint.h>

#include "wasm-rt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Called with each chunk a module writes to stdout (fd 1) or stderr (fd 2).
 * `text` is not NUL-terminated and is only valid during the call. Runs on
 * the thread that is inside the module's enter function. */
typedef void (*ClockworkSandboxLine)(void* ctx, int fd, const char* text, size_t len);

struct w2c_wasi__snapshot__preview1 {
    wasm_rt_memory_t* memory;    /* the calling module's memory; every access is range-checked */
    ClockworkSandboxLine line;   /* receives stdout and stderr output; NULL discards it */
    void* ctx;                   /* passed to line(); a module may also use it in the imports it implements */
};

/* Returns a pointer to `bytes` bytes at `offset` in a module's memory, or NULL if the range is not inside it. */
static inline void* clockwork_sandbox_in(const wasm_rt_memory_t* memory, uint64_t offset, uint64_t bytes) {
    if (offset > memory->size || bytes > memory->size - offset) return NULL;
    return memory->data + offset;
}

#ifdef __cplusplus
}
#endif
#endif
