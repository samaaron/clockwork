// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//
// Implements clockwork_client.h for a sandboxed core (sandbox_core.h).
//
// Clients never read module memory, except for the assets and returns lanes.
// clockwork_client_send() queues on core->in, clockwork_client_poll() reads
// core->out and core->outside, and the clock, the metrics and the page copy
// come from the copies clockwork_tick() makes after each block.
//
// Not implemented yet: regions other than METRICS, ASSETS and RETURNS, ring
// taps, audio taps and clockwork_client_scope_shape(). They return
// CLOCKWORK_E_ABSENT, the status the API already has for a feature an engine
// does not provide.
#include "sandbox_core.h"
#include "clockwork_module_layout.h"

#include "client_send_tap.h"    // the MIDI outlets' copies

#include "lanes/lanes.h"
#include "lanes/lanes_internal.h"

#include <cstring>
#include <mutex>
#include <new>

using clockwork::sandbox::Queued;

struct ClockworkClient {
    ClockworkCore* core = nullptr;
};

namespace {

ClockworkClient* fail(ClockworkStatus* out, ClockworkStatus s) {
    if (out) *out = s;
    return nullptr;
}

}  // namespace

extern "C" {

uint32_t clockwork_client_abi_version(void) { return CLOCKWORK_CLIENT_ABI_VERSION; }

// `base` is the pointer clockwork_lanes_base() returned. It is compared to find the core and never dereferenced.
ClockworkClient* clockwork_client_open_memory(void* base, uint32_t bytes, ClockworkStatus* out_status) {
    ClockworkCore* core = clockwork::sandbox::core_of(base);
    if (!core) return fail(out_status, CLOCKWORK_E_NOT_FOUND);
    if (bytes < core->header.arena_bytes) return fail(out_status, CLOCKWORK_E_ARG);
    ClockworkClient* c = new (std::nothrow) ClockworkClient;
    if (!c) return fail(out_status, CLOCKWORK_E_NOMEM);
    c->core = core;
    if (out_status) *out_status = CLOCKWORK_OK;
    return c;
}

void clockwork_client_close(ClockworkClient* c) { delete c; }

ClockworkStatus clockwork_client_info(ClockworkClient* c, ClockworkClientInfo* out) {
    if (!c || !out || out->struct_bytes < sizeof(ClockworkClientInfo)) return CLOCKWORK_E_ARG;
    *out = c->core->info;
    return CLOCKWORK_OK;
}

ClockworkCore* clockwork_client_core(const ClockworkClient* c) { return c ? c->core : nullptr; }

// Queues the message on core->in. CLOCKWORK_OK means it is queued: clockwork_tick() passes it to the module
// before the next block, or before a later one if the module's own ring is full.
ClockworkStatus clockwork_client_send(ClockworkClient* c, const uint8_t* osc, uint32_t bytes, uint32_t token) {
    if (!c || !osc || !bytes) return CLOCKWORK_E_ARG;
    ClockworkCore* core = c->core;
    if (!clockwork_core_live(core)) return CLOCKWORK_E_NO_INSTANCE;
    if (bytes > core->info.max_message_bytes) return CLOCKWORK_E_TOO_BIG;
    if (!core->in.put(osc, bytes, token)) return CLOCKWORK_E_FULL;
    clockwork::clientSent(clockwork_lanes_base(core), osc, bytes);
    return CLOCKWORK_OK;
}

// Returns messages from core->out (the module's replies) first, then from core->outside (messages from host
// threads). Only one thread may poll a core.
uint32_t clockwork_client_poll(ClockworkClient* c, ClockworkClientMessage* out, uint32_t max) {
    if (!c || !out || !max) return 0;
    ClockworkCore* core = c->core;
    Queued taken[64];
    uint32_t n = 0;
    core->outside.done();
    const uint32_t first = core->out.take(taken, max < 64 ? max : 64);
    for (uint32_t i = 0; i < first; i++) out[n++] = ClockworkClientMessage { taken[i].bytes, taken[i].length, taken[i].token, taken[i].sequence, taken[i].ntp };
    if (n < max) {
        const uint32_t room = max - n < 64 ? max - n : 64;
        const uint32_t second = core->outside.take(taken, room);
        for (uint32_t i = 0; i < second; i++) out[n++] = ClockworkClientMessage { taken[i].bytes, taken[i].length, taken[i].token, taken[i].sequence, taken[i].ntp };
    }
    // The queues now have free space: wake the control thread, which may be waiting for room to queue a reply.
    if (n)
        if (const ClockworkControlWaker* waker = core->waker.load(std::memory_order_acquire)) waker->wake(waker->ctx);
    return n;
}

void clockwork_client_count_undelivered(ClockworkClient*, uint32_t) {}

ClockworkStatus clockwork_client_wait(ClockworkClient* c, uint32_t* seen, uint32_t timeout_ms) {
    if (!c || !seen) return CLOCKWORK_E_ARG;
    const int moved = clockwork_egress_wait(c->core, seen, timeout_ms);
    return moved > 0 ? CLOCKWORK_OK : moved == 0 ? CLOCKWORK_E_TIMEOUT : CLOCKWORK_E_CLOSED;
}

void clockwork_client_wake(ClockworkClient* c) {
    if (c) clockwork_egress_wake(c->core);
}

// Returns the clock values clockwork_tick() copied after the last block.
ClockworkStatus clockwork_client_clock(ClockworkClient* c, ClockworkClientClock* out) {
    if (!c || !out || out->struct_bytes < sizeof(ClockworkClientClock)) return CLOCKWORK_E_ARG;
    ClockworkCore* core = c->core;
    uint64_t words[5];
    uint32_t before, after;
    do {
        before = core->clockSeq.load(std::memory_order_acquire);
        for (int i = 0; i < 5; i++) words[i] = core->clockWords[i].load(std::memory_order_relaxed);
        after = core->clockSeq.load(std::memory_order_acquire);
    } while (before != after || (before & 1u));
    if (before == 0) return CLOCKWORK_E_ABSENT;
    ClockworkClientClock now {};
    now.struct_bytes = sizeof now;
    std::memcpy(&now.bpm, &words[0], 8);
    std::memcpy(&now.beat_origin_ntp, &words[1], 8);
    std::memcpy(&now.is_playing_at_ntp, &words[2], 8);
    now.is_playing = static_cast<int32_t>(static_cast<uint32_t>(words[3]));
    now.flags = static_cast<uint32_t>(words[3] >> 32);
    now.meter_num = static_cast<int32_t>(static_cast<uint32_t>(words[4]));
    now.meter_den = static_cast<int32_t>(static_cast<uint32_t>(words[4] >> 32));
    *out = now;
    return CLOCKWORK_OK;
}

// ASSETS and RETURNS are returned as pointers into module memory (sandbox_core.h explains why only these two).
// The pointers stay good: module memory does not move. ASSETS has the size clockwork_client_grow_assets() last
// gave it. METRICS is the copy clockwork_tick() refreshes after each block.
ClockworkStatus clockwork_client_region(ClockworkClient* c, ClockworkRegionId id, ClockworkRegion* out) {
    if (!c || !out) return CLOCKWORK_E_ARG;
    ClockworkCore* core = c->core;
    *out = ClockworkRegion {};
    uint32_t where = 0, bytes = 0;
    if (id == CLOCKWORK_REGION_METRICS && core->metrics) {
        out->base = core->metrics;
        out->bytes = core->metricsWords * 4;
        return CLOCKWORK_OK;
    }
    if (id == CLOCKWORK_REGION_ASSETS) { where = core->assetsAt; bytes = core->assetsBytes.load(std::memory_order_acquire); }
    else if (id == CLOCKWORK_REGION_RETURNS) { where = core->returnsAt; bytes = core->returnsBytes; }
    void* base = bytes ? clockwork_sandbox_lane(core->module, where, bytes) : nullptr;
    if (!base) return CLOCKWORK_E_ABSENT;
    out->base = base;
    out->bytes = bytes;
    out->writable = id == CLOCKWORK_REGION_ASSETS;
    return CLOCKWORK_OK;
}

// Takes the pages from the system here, on the caller's thread, and stores the lane's new size. clockwork_tick()
// sets the module's memory size from it before the next block's messages (sandbox_core.h).
ClockworkStatus clockwork_client_grow_assets(ClockworkClient* c, uint32_t bytes) {
    if (!c) return CLOCKWORK_E_ARG;
    ClockworkCore* core = c->core;
    const uint64_t page = 65536;
    const uint64_t more = (static_cast<uint64_t>(bytes) + page - 1) / page * page;
    const std::lock_guard<std::mutex> one(core->growing);
    const uint64_t have = core->assetsBytes.load(std::memory_order_relaxed);
    if (!have) return CLOCKWORK_E_ABSENT;
    if (!more) return CLOCKWORK_OK;
    const uint64_t end = core->assetsAt + have;
    if (end + more > CLOCKWORK_MODULE_MAX_BYTES) return CLOCKWORK_E_TOO_BIG;
    if (!clockwork_sandbox_commit(core->module, end, more)) return CLOCKWORK_E_NOMEM;
    core->assetsBytes.store(static_cast<uint32_t>(have + more), std::memory_order_release);
    return CLOCKWORK_OK;
}

// Not implemented. A native core's clients read the scope region in place; here only clockwork_tick() can read
// module memory. Scope windows are still available through clockwork_client_copy().
ClockworkStatus clockwork_client_scope_shape(ClockworkClient*, ClockworkScopeShape* out) {
    if (out) *out = ClockworkScopeShape {};
    return CLOCKWORK_E_ABSENT;
}

// Picks the copy to return for a request. That is the latest copy, with one exception. A request with STATE gets
// the newest copy that has the state when the latest copy has none and the latest clockwork_client_copy() call
// that returned a copy had requested STATE too. clockwork_tick() has then kept no copy since that call: the host
// is not rendering, or no block has ended yet. A reader that starts requests STATE until a copy has the state, so
// its second request returns one, however old, whether or not the host renders. Call with k.lock held.
static const uint8_t* copy_for(const ClockworkCore::Copy& k, uint32_t parts, uint32_t& bytes) {
    const bool second = (parts & CLOCKWORK_COPY_STATE) && k.returnedForState && k.stateBytes;
    const bool state = k.latestHasState || second;
    bytes = state ? k.stateBytes : k.bytes;
    return state ? k.state : k.data;
}

// Records `parts` and `wants` for the copy clockwork_tick() makes after the next block. Call with k.lock held.
static void want(ClockworkCore::Copy& k, uint32_t parts, const ClockworkCopyWant* wants, uint32_t count) {
    k.parts = parts;
    k.count = count;
    if (count) std::memcpy(k.wants, wants, count * sizeof(ClockworkCopyWant));
}

// clockwork_tick() makes the copies (sandbox_core.h). This returns the size of the copy clockwork_client_copy()
// would return now (see copy_for), and records the request as that call does.
uint32_t clockwork_client_copy_bytes(ClockworkClient* c, uint32_t parts, const ClockworkCopyWant* wants, uint32_t count) {
    if (!c || count > ClockworkCore::Copy::kWants || (count && !wants)) return 0;
    ClockworkCore::Copy& k = c->core->copy;
    while (k.lock.test_and_set(std::memory_order_acquire)) {}
    uint32_t bytes = 0;
    copy_for(k, parts, bytes);
    want(k, parts, wants, count);
    k.lock.clear(std::memory_order_release);
    k.wanted.store(true, std::memory_order_release);
    return bytes;
}

// Returns 0 when the copy picked is larger than `bytes`. clockwork_tick() can have made a larger copy since the
// caller read the size, and the caller then reads the size again.
uint32_t clockwork_client_copy(ClockworkClient* c, uint32_t parts, const ClockworkCopyWant* wants, uint32_t count,
                               void* out, uint32_t bytes) {
    if (!c || !out || count > ClockworkCore::Copy::kWants || (count && !wants)) return 0;
    ClockworkCore::Copy& k = c->core->copy;
    uint32_t made = 0;
    while (k.lock.test_and_set(std::memory_order_acquire)) {}
    uint32_t have = 0;
    const uint8_t* from = copy_for(k, parts, have);
    if (have && have <= bytes) {
        std::memcpy(out, from, have);
        made = have;
        k.returnedForState = (parts & CLOCKWORK_COPY_STATE) != 0;
    }
    want(k, parts, wants, count);
    k.lock.clear(std::memory_order_release);
    k.wanted.store(true, std::memory_order_release);
    return made;
}

}  // extern "C"
