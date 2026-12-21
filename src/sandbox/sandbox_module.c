/* SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
 * Copyright (c) 2026 Sam Aaron
 *
 * Implements sandbox_module.h: the module's memory, its imports and trap
 * handling. This file is C because it is compiled with wasm2c's runtime
 * (wasm-rt), and a trap leaves the module with that runtime's longjmp.
 */
#include "sandbox_module.h"
#include "sandbox_imports.h"

#include "clockwork_module.h"
#include "wasm-rt-impl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#define PAGE_BYTES 65536u

/* The context wasm2c passes to this module's "env" imports. The WASI imports that every module shares are in
 * sandbox_imports.c; the module's other imports are below. */
struct w2c_env { ClockworkSandboxModule* module; };

struct ClockworkSandboxModule {
    w2c_clockwork instance;
    struct w2c_env env;
    struct w2c_wasi__snapshot__preview1 wasi;
    bool live;           /* wasm2c_clockwork_instantiate() succeeded, so there is an instance to free */
    char stopped[160];   /* trap message; empty until the module traps */
};

/* ── Module memory by offset ───────────────────────────────────────────── */

void* clockwork_sandbox_at(ClockworkSandboxModule* m, uint64_t offset, uint64_t bytes) {
    return clockwork_sandbox_in(&m->instance.w2c_memory, offset, bytes);
}

bool clockwork_sandbox_text(ClockworkSandboxModule* m, uint64_t offset, char* out, size_t out_bytes) {
    if (out_bytes) out[0] = 0;
    const uint64_t size = m->instance.w2c_memory.size;
    if (!out_bytes || offset >= size) return false;
    const char* from = (const char*)m->instance.w2c_memory.data + offset;
    const char* end = memchr(from, 0, (size_t)(size - offset));
    if (!end) return false;
    size_t n = (size_t)(end - from);
    if (n > out_bytes - 1) n = out_bytes - 1;
    memcpy(out, from, n);
    out[n] = 0;
    return true;
}

uint64_t clockwork_sandbox_memory_bytes(const ClockworkSandboxModule* m) { return m->instance.w2c_memory.size; }

bool clockwork_sandbox_grow(ClockworkSandboxModule* m, uint64_t bytes, uint64_t* offset_of_new) {
    const uint64_t pages = (bytes + PAGE_BYTES - 1) / PAGE_BYTES;
    const uint64_t was = wasm_rt_grow_memory(&m->instance.w2c_memory, pages);
    if (was == (uint64_t)-1) return false;
    if (offset_of_new) *offset_of_new = was * PAGE_BYTES;
    return true;
}

static uint64_t limit_of(const wasm_rt_memory_t* memory) { return memory->max_pages * (uint64_t)PAGE_BYTES; }

bool clockwork_sandbox_commit(ClockworkSandboxModule* m, uint64_t from, uint64_t bytes) {
    const wasm_rt_memory_t* memory = &m->instance.w2c_memory;
    const uint64_t limit = limit_of(memory);
    if (from % PAGE_BYTES || bytes % PAGE_BYTES || from > limit || bytes > limit - from) return false;
    if (!bytes) return true;
#if !WASM_RT_USE_MMAP
    return false;   /* nothing is reserved to take pages in: growing would move the memory */
#elif defined(_WIN32)
    return VirtualAlloc(memory->data + from, (SIZE_T)bytes, MEM_COMMIT, PAGE_READWRITE) != NULL;
#else
    return mprotect(memory->data + from, (size_t)bytes, PROT_READ | PROT_WRITE) == 0;
#endif
}

void clockwork_sandbox_publish(ClockworkSandboxModule* m, uint64_t bytes) {
    wasm_rt_memory_t* memory = &m->instance.w2c_memory;
    if (bytes <= memory->size || bytes > limit_of(memory)) return;
    memory->pages = bytes / PAGE_BYTES;
    memory->size = memory->pages * PAGE_BYTES;
}

void* clockwork_sandbox_lane(ClockworkSandboxModule* m, uint64_t offset, uint64_t bytes) {
    const wasm_rt_memory_t* memory = &m->instance.w2c_memory;
    const uint64_t limit = limit_of(memory);
    if (offset > limit || bytes > limit - offset) return NULL;
    return memory->data + offset;
}

/* ── Imports ───────────────────────────────────────────────────────────── */
/* The module's imports other than the shared WASI ones (sandbox_imports.c).
 * The module gets no environment variables and no working directory, and
 * nothing needs to happen when its memory grows. An address outside the
 * memory traps the module (WASM_RT_TRAP_OOB). */

static void* must(const wasm_rt_memory_t* memory, uint64_t offset, uint64_t bytes) {
    void* p = clockwork_sandbox_in(memory, offset, bytes);
    if (!p) wasm_rt_trap(WASM_RT_TRAP_OOB);
    return p;
}

/* environ_sizes_get and environ_get report an empty environment. */
u32 w2c_wasi__snapshot__preview1_environ_sizes_get(struct w2c_wasi__snapshot__preview1* w, u32 count, u32 bytes) {
    const uint32_t none = 0;
    memcpy(must(w->memory, count, 4), &none, 4);
    memcpy(must(w->memory, bytes, 4), &none, 4);
    return 0;
}
/* The parameter after `w` is not named `environ`: on Windows that name is a macro (stdlib.h). */
u32 w2c_wasi__snapshot__preview1_environ_get(struct w2c_wasi__snapshot__preview1* w, u32 pointers, u32 buf) { (void)w; (void)pointers; (void)buf; return 0; }
/* getcwd fails with ENOENT (-44). */
u32 w2c_env_0x5F_syscall_getcwd(struct w2c_env* e, u32 buf, u32 size) { (void)e; (void)buf; (void)size; return (u32)-44; }
/* No code keeps a pointer into the memory (see clockwork_sandbox_at), so growth needs no action. */
void w2c_env_emscripten_notify_memory_growth(struct w2c_env* e, u32 index) { (void)e; (void)index; }

/* ── Instance lifetime and traps ───────────────────────────────────────── */

static void instantiate(void* arg) {
    ClockworkSandboxModule* m = arg;
    wasm2c_clockwork_instantiate(&m->instance, &m->env, &m->wasi);
    m->live = true;
    w2c_clockwork_0x5Finitialize(&m->instance);   /* runs libc start-up and the static constructors */
}

ClockworkSandboxModule* clockwork_sandbox_module_new(ClockworkSandboxLine line, void* ctx) {
    ClockworkSandboxModule* m = calloc(1, sizeof *m);
    if (!m) return NULL;
    m->env.module = m;
    m->wasi.memory = &m->instance.w2c_memory;
    m->wasi.line = line;
    m->wasi.ctx = ctx;
    if (!wasm_rt_is_initialized()) wasm_rt_init();
    if (!clockwork_sandbox_enter(m, instantiate, m)) {
        clockwork_sandbox_module_free(m);
        return NULL;
    }
    return m;
}

void clockwork_sandbox_module_free(ClockworkSandboxModule* m) {
    if (!m) return;
    if (m->live) wasm2c_clockwork_free(&m->instance);
    free(m);
}

struct w2c_clockwork* clockwork_sandbox_instance(ClockworkSandboxModule* m) { return &m->instance; }

const char* clockwork_sandbox_stopped(const ClockworkSandboxModule* m) { return m->stopped[0] ? m->stopped : NULL; }

bool clockwork_sandbox_enter(ClockworkSandboxModule* m, void (*fn)(void* arg), void* arg) {
    if (m->stopped[0]) return false;
    const wasm_rt_trap_t trap = wasm_rt_impl_try();
    if (trap != WASM_RT_TRAP_NONE) {
        /* wasm-rt longjmps back into wasm_rt_impl_try() when the module traps, and execution continues here. */
        snprintf(m->stopped, sizeof m->stopped, "%s", wasm_rt_strerror(trap));
        return false;
    }
    fn(arg);
    return true;
}
