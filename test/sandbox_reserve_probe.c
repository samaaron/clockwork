/* SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
 * Copyright (c) 2026 Sam Aaron
 *
 * Test helper for clockwork_sandbox_tests (test_sandbox_embed.cpp). It is C because wasm_rt_impl_try() is a setjmp
 * and a trap returns to it with longjmp.
 */
#include "sandbox_compat.h"
#include "wasm-rt.h"
#include "wasm-rt-exceptions.h"
#include "wasm-rt-impl.h"

/* Calls clockwork_add_carry_u64() (sandbox_compat.h), which is static inline and so not callable from the C++
 * test file. Returns 1 if it stores `sum` and returns `carry`, else 0. */
int clockwork_test_add_carry(unsigned char carry_in, uint64_t a, uint64_t b, uint64_t sum, unsigned char carry) {
    uint64_t got = 0;
    const unsigned char out = clockwork_add_carry_u64(carry_in, a, b, &got);
    return got == sum && out == carry;
}

/* Calls wasm_rt_allocate_memory() for a 32-bit memory of `initial_pages` to `max_pages` 64 KiB pages, inside
 * wasm_rt_impl_try() as clockwork_sandbox_enter() does. Returns 0 if the memory was allocated (it is freed again),
 * 1 if the call trapped with WASM_RT_TRAP_EXHAUSTION and -1 if it trapped with any other code. */
int clockwork_test_reserve(uint64_t initial_pages, uint64_t max_pages) {
    static wasm_rt_memory_t memory;
    if (!wasm_rt_is_initialized()) wasm_rt_init();
    const wasm_rt_trap_t trap = wasm_rt_impl_try();
    if (trap != WASM_RT_TRAP_NONE) return trap == WASM_RT_TRAP_EXHAUSTION ? 1 : -1;
    wasm_rt_allocate_memory(&memory, initial_pages, max_pages, false, 65536);
    wasm_rt_free_memory(&memory);
    return 0;
}
