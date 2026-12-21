/* SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
 * Copyright (c) 2026 Sam Aaron
 *
 * ClockworkSandboxModule: one instance of the sandboxed engine module.
 *
 * The module is the core, its Rust crates and the guest, compiled to
 * WebAssembly and translated to C by wasm2c (CLOCKWORK_SANDBOX_MODULE in
 * CMakeLists.txt). The generated C range-checks every load and store against
 * the module's own memory, so a memory bug in any of the three traps the
 * module instead of touching the rest of the host process.
 *
 * sandbox_module.c is the only native code that touches module memory or
 * calls module functions directly. It owns the memory, implements the
 * module's imports (time, stdout/stderr), gives the rest of src/sandbox
 * range-checked access by offset, and catches traps.
 *
 * Treat everything that comes out of the module as untrusted. Return values,
 * offsets, lengths and memory contents can hold anything if code inside the
 * module is buggy or compromised. Convert every offset to a pointer with
 * clockwork_sandbox_at(), which returns NULL unless the whole range is
 * inside the memory, and don't keep the pointer after the current use.
 *
 * Threading: the module has one stack, so only one thread may be inside
 * clockwork_sandbox_enter() at a time. The memory is not a shared
 * WebAssembly memory (the generated C uses plain loads and stores), so no
 * other thread may read or write it while a thread is inside. The assets
 * and returns lanes are the exception (sandbox_core.h).
 */
#ifndef CLOCKWORK_SANDBOX_MODULE_H
#define CLOCKWORK_SANDBOX_MODULE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sandbox_imports.h"

#ifdef __cplusplus
extern "C" {
#endif

struct w2c_clockwork;
typedef struct ClockworkSandboxModule ClockworkSandboxModule;

/* Instantiates the module and runs its constructors (_initialize). Returns
 * NULL if the memory can't be allocated or instantiation traps. `line`
 * receives the module's stdout and stderr output (sandbox_imports.h), which
 * includes its boot errors; NULL discards that output. */
ClockworkSandboxModule* clockwork_sandbox_module_new(ClockworkSandboxLine line, void* ctx);
void clockwork_sandbox_module_free(ClockworkSandboxModule* m);

/* The wasm2c instance, for calling the module's exports (clockwork_module.h)
 * from inside clockwork_sandbox_enter(). */
struct w2c_clockwork* clockwork_sandbox_instance(ClockworkSandboxModule* m);

/* Calls fn(arg); fn may call module exports. Returns false if the module
 * traps during the call, or trapped earlier (fn is then not called: a
 * trapped module is never entered again). A trap leaves fn by longjmp, so
 * fn must not hold objects with destructors. */
bool clockwork_sandbox_enter(ClockworkSandboxModule* m, void (*fn)(void* arg), void* arg);

/* The trap message, or NULL if the module has not trapped. */
const char* clockwork_sandbox_stopped(const ClockworkSandboxModule* m);

/* Returns a pointer to `bytes` bytes of module memory at `offset`, or NULL
 * unless the whole range is inside the memory at its current size. For the
 * thread that runs module code: the size is the module's, which
 * clockwork_sandbox_publish() changes. */
void* clockwork_sandbox_at(ClockworkSandboxModule* m, uint64_t offset, uint64_t bytes);

/* Copies the NUL-terminated string at `offset` into `out`, truncated to
 * out_bytes - 1 and always terminated. Returns false if `offset` is outside
 * the memory or there is no NUL before the end of the memory. */
bool clockwork_sandbox_text(ClockworkSandboxModule* m, uint64_t offset, char* out, size_t out_bytes);

/* clockwork_sandbox_memory_bytes() returns the current memory size.
 * clockwork_sandbox_grow() adds `bytes`, rounded up to 64 KiB pages, and
 * stores the offset of the new region in *offset_of_new. It returns false if
 * the memory can't grow that far. clockwork_init() uses it once, to make
 * room for the assets lane. */
uint64_t clockwork_sandbox_memory_bytes(const ClockworkSandboxModule* m);
bool clockwork_sandbox_grow(ClockworkSandboxModule* m, uint64_t bytes, uint64_t* offset_of_new);

/* Growing the memory while the module renders, in two steps.
 *
 * The memory's whole address range, up to the module's limit, is reserved
 * when the module is made (wasm-rt with WASM_RT_USE_MMAP), and growing takes
 * pages from the system inside that range. So the memory never moves, and a
 * pointer into it stays good.
 *
 * clockwork_sandbox_commit() takes the pages of [from, from + bytes) from the
 * system: a system call, for a host thread, one at a time. Both numbers are
 * whole 64 KiB pages and `from` is the end of what is already committed. The
 * host can write the new pages at once. The module cannot read them yet: its
 * memory size has not changed. Returns false if the range runs past the
 * module's limit or the system refuses the pages.
 *
 * clockwork_sandbox_publish() sets the module's memory size to `bytes`, if
 * that is more than it is: two assignments, for the thread that runs module
 * code, between two calls into the module.
 *
 * clockwork_sandbox_lane() returns a pointer to [offset, offset + bytes) of
 * the reserved range, or NULL if it runs past the module's limit. It does not
 * look at the module's memory size, so a host thread can call it while the
 * module renders. The caller reads and writes only pages it knows to be
 * committed. */
bool clockwork_sandbox_commit(ClockworkSandboxModule* m, uint64_t from, uint64_t bytes);
void clockwork_sandbox_publish(ClockworkSandboxModule* m, uint64_t bytes);
void* clockwork_sandbox_lane(ClockworkSandboxModule* m, uint64_t offset, uint64_t bytes);

#ifdef __cplusplus
}
#endif
#endif
