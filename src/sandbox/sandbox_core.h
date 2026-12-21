// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//
// ClockworkCore for a sandboxed build (CMake: CLOCKWORK_SANDBOX_DIR).
//
// In a sandboxed build the core, its Rust crates and the guest are compiled
// to one WebAssembly module and translated to C by wasm2c (sandbox_module.h).
// The embed layer, ClockGroup, the product front ends and the plugin stay
// native and call the same C API as in a native build (clockwork_core.h,
// lanes/lanes.h, clockwork_client.h). The files in src/sandbox implement that
// API on top of the module.
//
// Threading
//   Only one thread runs module code at a time: the audio thread inside
//   clockwork_tick(), or a host thread during attach, reconfigure and close,
//   when the audio thread is not rendering. No other thread reads or writes
//   module memory, apart from the assets and returns lanes (below). The web
//   build without SharedArrayBuffer works the same way: the AudioWorklet is
//   the only thread that touches the module
//   (js/workers/clockwork_audio_worklet.js). clockwork_tick() does the work
//   that worklet does around each block, with three queues in host memory
//   instead of postMessage:
//
//   in       clockwork_client_send() copies the message into `in`. Before
//            each block clockwork_tick() passes the queued messages to the
//            module's clockwork_client_send(). A message the module has no
//            room for stays queued for the next block.
//   out      After each block clockwork_tick() calls the module's
//            clockwork_client_poll(), copies each reply into `out` and wakes
//            the threads blocked in clockwork_client_wait().
//   outside  Messages that host threads create for clients: clockwork_log()
//            and the control thread's replies (sandbox_control.cpp).
//            clockwork_client_poll() returns `out` first, then `outside`.
//
//   After each block clockwork_tick() also copies the clock, the metrics and
//   the page copy out of the module. Clients read those copies.
//
// Assets and returns lanes
//   These are the only parts of module memory that host threads access
//   directly. A client's thread writes sample frames into the assets lane
//   and then sends the message that refers to them. The module does
//   not read those bytes until clockwork_tick() delivers that message, and
//   `in` keeps the two in order. The returns lane works the same way in the
//   other direction.
//
//   The assets lane is the top of module memory and grows while the module
//   renders (clockwork_client_grow_assets). The client's thread takes the new
//   pages from the system and stores the lane's new size in assetsBytes. It
//   can write them at once. clockwork_tick() sets the module's memory size
//   from assetsBytes before it delivers messages, so the module sees the
//   pages before any message that refers to them. Module memory does not
//   move when it grows (sandbox_module.h).
#pragma once

#include "sandbox_module.h"
#include "sandbox_queue.h"
#include "clockwork_arena.h"
#include "clockwork_client.h"
#include "clockwork_core.h"
#include "clockwork_profile.h"
#include "lanes/lanes.h"
#include "lanes/lanes_internal.h"
#include "shared_memory.h"
#include "workers/wait_word.h"

#include <atomic>
#include <cstdint>
#include <mutex>

struct w2c_clockwork;

struct ClockworkCore {
    ClockworkSandboxModule* module = nullptr;
    w2c_clockwork* inside = nullptr;

    // Offsets into module memory. Turn each into a pointer with at(), which checks the range.
    uint32_t core = 0;         // the module's ClockworkCore
    uint32_t arena = 0;        // arena base
    uint32_t client = 0;       // the module's ClockworkClient: clockwork_tick() sends and polls with it
    uint32_t timeAt = 0;       // scratch: a ClockworkBlockTime
    uint32_t pollAt = 0;       // scratch: one ClockworkClientMessage in the module's layout
    uint32_t smallAt = 0;      // scratch: kSmall bytes for small arguments and results
    uint32_t sendAt = 0;       // scratch: one message, sendBytes long
    uint32_t sendBytes = 0;
    uint32_t copyAt = 0;       // scratch: output of the module's clockwork_client_copy(), copyBytes long
    uint32_t copyBytes = 0;
    uint32_t assetsAt = 0, returnsAt = 0, returnsBytes = 0;
    // The assets lane's size: the pages taken from the system so far. clockwork_client_grow_assets() raises it
    // under `growing`, on a client's thread; clockwork_tick() sets the module's memory size from it.
    std::atomic<uint32_t> assetsBytes { 0 };
    std::mutex growing;
    uint32_t engineBytes = 0;  // size of the engine memory block: the arena plus the guest's memory
    static constexpr uint32_t kSmall = 4096;

    // Arguments of the last clockwork_init()
    bool laidOut = false;      // clockwork_init() has claimed module memory and placed the lanes (done once)
    double rate = 0;
    uint32_t block = 0, inChannels = 0, outChannels = 0;
    ClockworkProfile profile {};
    bool profiled = false;

    // Queues in host memory (see the top of this file)
    clockwork::sandbox::Queue in      { 1u << 21 };   // client -> module
    clockwork::sandbox::Queue out     { 1u << 20 };   // module -> client; only clockwork_tick() writes it
    clockwork::sandbox::Queue outside { 1u << 18 };   // host threads -> client
    // The time of the latest block the module rendered (NTP 32.32), which clockwork_tick() stores. A message the
    // host queues itself carries it (ClockworkClientMessage::ntp), as a reply from the module carries the time the
    // module wrote it with.
    std::atomic<uint64_t> blockNtp { 0 };
    std::atomic<uint32_t> dropped { 0 };              // messages the module rejected with a status other than E_FULL

    // State that clients wait on and read
    ClockworkWaitWord said;                           // bumped per queued message; clockwork_client_wait() waits on it
    // Copy of the module's ClockworkClientClock. clockwork_tick() writes it after each block and
    // clockwork_client_clock() reads it as a seqlock: clockSeq is odd during a write and 0 before the first one.
    // clockWords holds the three times as bit patterns, then playing and flags, then the meter.
    std::atomic<uint32_t> clockSeq { 0 };
    std::atomic<uint64_t> clockWords[5] {};
    ClockworkClientInfo info {};
    ClockworkArenaHeader header {};                   // copy of the module's arena header; see core_of()
    // Copy of the module's metrics region, one atomic word per 4 bytes. clockwork_tick() refreshes it after each
    // block and clockwork_client_region(METRICS) returns it.
    uint32_t metricsAt = 0;                           // offset of the metrics region in module memory
    uint32_t metricsWords = 0;
    std::atomic<uint32_t>* metrics = nullptr;

    // The copies that clockwork_client_copy() returns. Only clockwork_tick() can read module memory, so it makes the
    // copies: one in clockwork_init() with STATE (what a reader requests first), then one per block
    // while `wanted` is set, with the parts and wants of the latest clockwork_client_copy() call. That call
    // returns the latest copy, so the first call after the parts or wants change gets a copy made for the
    // previous ones. The copy's header lists the parts it contains.
    struct Copy {
        static constexpr uint32_t kWants = 256;
        std::atomic<bool> wanted { false };
        std::atomic_flag lock = ATOMIC_FLAG_INIT;     // spin lock around every field below; clockwork_tick() only try-locks it
        uint32_t parts = 0;                           // of the latest request, with wants and count
        ClockworkCopyWant wants[kWants] {};
        uint32_t count = 0;
        // Two buffers of `room` bytes each: the newest copy made without the state, and the newest made with it.
        // The second is kept for a reader that starts while the latest copy has no state and the host is not
        // rendering, such as a plugin's editor opened a second time (sandbox_client.cpp's copy_for).
        uint8_t* data = nullptr;
        uint32_t bytes = 0;                           // valid bytes in data; 0 before the first copy without the state
        uint8_t* state = nullptr;
        uint32_t stateBytes = 0;                      // valid bytes in state; 0 before the first copy with it
        bool latestHasState = false;                  // which of the two buffers holds the latest copy
        bool returnedForState = false;                // the latest clockwork_client_copy() call that returned a copy had requested STATE
        uint32_t room = 0;
    } copy;

    // Control side (lanes_internal.h): the embed layer uses it to answer gamepad requests off the audio thread.
    // While `side` is set, clockwork_host_forward() is on in the module, so the module returns each request it
    // cannot answer as a "#bundle" reply. clockwork_tick() passes that request to side->offer(). offer() writes
    // the requests it accepts to `control` (clockwork_control_ring_write) and the side's thread reads them
    // (drainControlRing). clockwork_tick() rejects the others with clockwork_sys_refuse().
    struct ControlRing {
        ControlRingCursors cursors;
        uint8_t bytes[CONTROL_RING_SIZE - CONTROL_RING_HEADER_SIZE];
    };
    ControlRing* control = nullptr;
    std::atomic<const ClockworkControlSide*> side { nullptr };
    std::atomic<const ClockworkControlWaker*> waker { nullptr };
    std::atomic<uint32_t> wanted { 0 };               // event kinds set with clockwork_client_wants()

    // Traps. enter() sets `trapped` when the module traps; clockwork_core_fault() then returns the reason. trapNext
    // is set by clockwork_core_test_trap() and makes the next clockwork_tick() trap the module.
    std::atomic<bool> trapped { false };
    std::atomic<bool> trapNext { false };

    // Lifetime
    std::atomic<uint32_t> holds { 0 };
    std::atomic<bool> closing { false };
    char bootError[512] = {};
    char stoppedLogged = 0;      // the "sandbox module trapped" message has been queued
};

namespace clockwork::sandbox {

// Returns the core whose `header` member is at `base` (the pointer clockwork_lanes_base() returned), or null.
ClockworkCore* core_of(const void* base);

// Queues a message for the core's clients on `outside` and wakes waiters. For host threads, not the audio thread.
void queue_outside(ClockworkCore* core, const uint8_t* osc, uint32_t length, uint32_t token);

// Returns a pointer to `bytes` bytes of module memory at `offset`, or null if the range is not inside the memory.
// For the thread that runs module code (sandbox_module.h).
inline void* at(ClockworkCore* core, uint64_t offset, uint64_t bytes) {
    return clockwork_sandbox_at(core->module, offset, bytes);
}

// Calls f() inside the module. Returns false if the module has trapped, now or earlier. On a trap, f's frames are
// skipped by longjmp, so f must not hold objects with destructors.
template <class F>
bool enter(ClockworkCore* core, F& f) {
    const bool ok = clockwork_sandbox_enter(core->module, [](void* a) { (*static_cast<F*>(a))(); }, &f);
    if (!ok) core->trapped.store(true, std::memory_order_release);
    return ok;
}

}  // namespace clockwork::sandbox
