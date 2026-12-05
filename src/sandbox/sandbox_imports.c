/* SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
 * Copyright (c) 2026 Sam Aaron
 *
 * The four WASI imports declared in sandbox_imports.h. An address outside
 * the calling module's memory traps that module (WASM_RT_TRAP_OOB).
 */
#include "sandbox_imports.h"

#include "wasm-rt-impl.h"

#include <string.h>
#include <time.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

static void* must(const struct w2c_wasi__snapshot__preview1* w, uint64_t offset, uint64_t bytes) {
    void* p = clockwork_sandbox_in(w->memory, offset, bytes);
    if (!p) wasm_rt_trap(WASM_RT_TRAP_OOB);
    return p;
}

/* Clock 0 is the wall clock in nanoseconds since 1970. Any other id is the monotonic clock. */
static uint64_t now_ns(uint32_t clock) {
#ifdef _WIN32
    if (clock == 0) {
        FILETIME ft;
        GetSystemTimePreciseAsFileTime(&ft);
        const uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;   /* 100 ns since 1601 */
        return (t - 116444736000000000ull) * 100ull;
    }
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)(c.QuadPart / f.QuadPart) * 1000000000ull
         + (uint64_t)(c.QuadPart % f.QuadPart) * 1000000000ull / (uint64_t)f.QuadPart;
#else
    struct timespec ts;
    clock_gettime(clock == 0 ? CLOCK_REALTIME : CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

uint32_t w2c_wasi__snapshot__preview1_clock_time_get(struct w2c_wasi__snapshot__preview1* w, uint32_t clock, uint64_t precision, uint32_t out) {
    (void)precision;
    const uint64_t t = now_ns(clock);
    memcpy(must(w, out, 8), &t, 8);
    return 0;
}

/* Only fd 1 (stdout) and fd 2 (stderr) exist. */
uint32_t w2c_wasi__snapshot__preview1_fd_write(struct w2c_wasi__snapshot__preview1* w, uint32_t fd, uint32_t iov, uint32_t count, uint32_t written) {
    if (fd != 1 && fd != 2) return 8;   /* EBADF */
    uint32_t total = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t at, len;
        memcpy(&at, must(w, (uint64_t)iov + 8ull * i, 4), 4);
        memcpy(&len, must(w, (uint64_t)iov + 8ull * i + 4, 4), 4);
        if (len) {
            const char* text = must(w, at, len);
            if (w->line) w->line(w->ctx, (int)fd, text, len);
        }
        total += len;
    }
    memcpy(must(w, written, 4), &total, 4);
    return 0;
}

uint32_t w2c_wasi__snapshot__preview1_fd_close(struct w2c_wasi__snapshot__preview1* w, uint32_t fd) {
    (void)w; (void)fd;
    return 0;
}

uint32_t w2c_wasi__snapshot__preview1_fd_seek(struct w2c_wasi__snapshot__preview1* w, uint32_t fd, uint64_t offset, uint32_t whence, uint32_t out) {
    (void)w; (void)fd; (void)offset; (void)whence; (void)out;
    return 70;   /* ESPIPE: stdout and stderr can't seek */
}
