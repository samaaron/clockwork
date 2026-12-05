/* SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
 * Copyright (c) 2026 Sam Aaron
 *
 * Included first in every C file of the sandbox module library (a forced
 * include, src/sandbox/CMakeLists.txt). wasm2c's generated C includes no
 * header of ours, so this is the only way to put a definition in front of it.
 */
#ifndef CLOCKWORK_SANDBOX_COMPAT_H
#define CLOCKWORK_SANDBOX_COMPAT_H

#include <stdint.h>

/* Adds a, b and carry_in, stores the low 64 bits in *sum and returns the
 * carry out (1 if the sum does not fit in 64 bits). The x86-64 intrinsic
 * _addcarry_u64() does the same. */
static inline unsigned char clockwork_add_carry_u64(unsigned char carry_in, uint64_t a, uint64_t b, uint64_t* sum) {
    const uint64_t partial = a + b;
    *sum = partial + carry_in;
    return (unsigned char)((partial < a) | (*sum < partial));
}

/* wasm2c's generated C checks every memory access with checked_add_u64(),
 * and when the compiler is MSVC that function calls _addcarry_u64(). MSVC
 * has that intrinsic only for x86-64. For arm64 it compiles the call as a
 * call to an undeclared function, and the link fails (LNK2001: unresolved
 * external symbol _addcarry_u64). On MSVC for any other processor, make the
 * call go to clockwork_add_carry_u64() instead. */
#if defined(_MSC_VER) && !defined(_M_X64)
#define _addcarry_u64 clockwork_add_carry_u64
#endif

#endif
