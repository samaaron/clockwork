/* SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
 * Copyright (c) 2026 Sam Aaron
 *
 * Compiles wasm2c's memory implementation (wasm-rt-mem-impl.c) with a trap
 * in place of each abort() call.
 *
 * wasm_rt_allocate_memory() calls abort() when it cannot reserve or commit
 * a module's memory: mmap() or mprotect() fails, or the size overflows. In
 * a plugin, abort() ends the host's process. With the trap, the failure
 * returns to clockwork_sandbox_enter() instead. The only caller is
 * wasm2c_clockwork_instantiate(), which clockwork_sandbox_module_new() runs
 * inside clockwork_sandbox_enter(), so clockwork_sandbox_module_new()
 * returns NULL and clockwork_core_new() reports CLOCKWORK_E_NOMEM.
 *
 * wasm-rt-impl.c is compiled unchanged and keeps its abort() calls. The one
 * in WASM_RT_LONGJMP runs when a trap happens outside
 * clockwork_sandbox_enter(), where there is nothing to return to, and a
 * trap in its place would call itself.
 *
 * <stdlib.h> is included before the macro is defined, so that the
 * declaration of abort() is not rewritten by it.
 */
#include <stdlib.h>

#include "wasm-rt.h"

#define abort() wasm_rt_trap(WASM_RT_TRAP_EXHAUSTION)
#include "wasm-rt-mem-impl.c"
