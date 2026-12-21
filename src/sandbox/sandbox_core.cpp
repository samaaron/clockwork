// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//
// Implements the core's C API (clockwork_core.h, lanes/lanes.h,
// lanes/lanes_internal.h) for a sandboxed core (sandbox_core.h). Each
// function has the contract documented for the native function of the same
// name, and most call the module export of that name through enter().
// Arguments are passed as numbers, or copied into scratch buffers allocated
// in the module. Results are numbers, or offsets that at() range-checks
// before anything is read.
#include "sandbox_core.h"
#include "clock/timetag.h"

#include "clockwork_module.h"
#include "clockwork_module_layout.h"
#include "clockwork_clock_state.h"
#include "IngressCallCtx.h"
#include "clockwork_config.h"
#include "clockwork_sys.h"
#include "lanes/lanes.h"
#include "lanes/lanes_internal.h"
#include "osc_debug.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

using clockwork::sandbox::at;
using clockwork::sandbox::Queued;

namespace {

using clockwork::sandbox::enter;

std::mutex gCoresLock;
std::vector<ClockworkCore*> gCores;

// Receives the module's stdout and stderr output (sandbox_imports.h) and queues each chunk on c->out as a
// /clockwork/debug message, so clients see it: an assertion message printed just before a trap, for example. It
// runs on the thread that is inside clockwork_sandbox_enter(), and no other thread writes c->out at that time.
void line(void* ctx, int, const char* text, size_t len) {
    auto* c = static_cast<ClockworkCore*>(ctx);
    while (len && (text[len - 1] == '\n' || text[len - 1] == '\r')) --len;
    if (!c || !len) return;
    char pkt[1024] = {};
    const uint32_t bytes = clockwork::buildDebugOsc(pkt, text, static_cast<uint32_t>(std::min<size_t>(len, 960)));
    if (c->out.put(reinterpret_cast<const uint8_t*>(pkt), bytes, 0, c->blockNtp.load(std::memory_order_relaxed))) clockwork::bump(c->said);
}

// Copies `n` bytes to `offset` in module memory. Returns false if the range is outside the memory.
bool into(ClockworkCore* c, uint32_t offset, const void* bytes, uint32_t n) {
    void* to = at(c, offset, n);
    if (!to) return false;
    if (n) std::memcpy(to, bytes, n);
    return true;
}

template <class T>
bool out_of(ClockworkCore* c, uint32_t offset, T& value) {
    const void* from = at(c, offset, sizeof(T));
    if (!from) return false;
    std::memcpy(&value, from, sizeof(T));
    return true;
}

// ClockworkClientMessage as the module lays it out: its pointers are 32-bit offsets.
struct ModuleMessage { uint32_t bytes, length, token, sequence; uint64_t ntp; };

// Copies the module's client clock into c->clockWords (sandbox_core.h).
void copy_clock(ClockworkCore* c) {
    ClockworkClientClock now {};
    now.struct_bytes = sizeof now;
    if (!into(c, c->smallAt, &now, sizeof now)) return;
    if (w2c_clockwork_clockwork_client_clock(c->inside, c->client, c->smallAt) != CLOCKWORK_OK) return;
    if (!out_of(c, c->smallAt, now)) return;
    uint64_t words[5];
    std::memcpy(&words[0], &now.bpm, 8);
    std::memcpy(&words[1], &now.beat_origin_ntp, 8);
    std::memcpy(&words[2], &now.is_playing_at_ntp, 8);
    words[3] = static_cast<uint32_t>(now.is_playing) | static_cast<uint64_t>(now.flags) << 32;
    words[4] = static_cast<uint32_t>(now.meter_num) | static_cast<uint64_t>(static_cast<uint32_t>(now.meter_den)) << 32;
    c->clockSeq.fetch_add(1, std::memory_order_acq_rel);
    for (int i = 0; i < 5; i++) c->clockWords[i].store(words[i], std::memory_order_relaxed);
    c->clockSeq.fetch_add(1, std::memory_order_release);
}

// Copies the module's metrics region into c->metrics, one word at a time (sandbox_core.h).
void copy_metrics(ClockworkCore* c) {
    if (!c->metrics) return;
    const void* from = at(c, c->metricsAt, static_cast<uint64_t>(c->metricsWords) * 4);
    if (!from) return;
    for (uint32_t i = 0; i < c->metricsWords; i++) {
        uint32_t word;
        std::memcpy(&word, static_cast<const uint8_t*>(from) + 4u * i, 4);
        c->metrics[i].store(word, std::memory_order_relaxed);
    }
}

// Makes a new page copy if a reader has called clockwork_client_copy() since the last one (sandbox_core.h).
void make_copy(ClockworkCore* c) {
    ClockworkCore::Copy& k = c->copy;
    if (!k.wanted.exchange(false, std::memory_order_acq_rel)) return;
    static_assert(ClockworkCore::Copy::kWants * sizeof(ClockworkCopyWant) <= ClockworkCore::kSmall, "the wants fit the module's small room");
    uint32_t parts, count;
    const uint32_t wantsAt = c->smallAt;
    void* wants = at(c, wantsAt, ClockworkCore::Copy::kWants * sizeof(ClockworkCopyWant));
    if (!wants) return;
    // Try-lock only: the audio thread must not wait for a reader that is copying out. If the lock is taken, skip
    // this block and make the copy after the next one.
    if (k.lock.test_and_set(std::memory_order_acquire)) {
        k.wanted.store(true, std::memory_order_release);
        return;
    }
    parts = k.parts;
    count = k.count;
    std::memcpy(wants, k.wants, count * sizeof(ClockworkCopyWant));
    k.lock.clear(std::memory_order_release);
    const uint32_t need = w2c_clockwork_clockwork_client_copy_bytes(c->inside, c->client, parts, count ? wantsAt : 0, count);
    if (!need || need > (64u << 20)) return;
    if (need > c->copyBytes) {
        if (c->copyAt) w2c_clockwork_clockwork_worklet_free(c->inside, c->copyAt);
        c->copyAt = w2c_clockwork_clockwork_worklet_alloc(c->inside, need);
        c->copyBytes = c->copyAt ? need : 0;
        if (!c->copyAt) return;
    }
    const uint32_t made = w2c_clockwork_clockwork_client_copy(c->inside, c->client, parts, count ? wantsAt : 0, count, c->copyAt, c->copyBytes);
    const void* from = made ? at(c, c->copyAt, made) : nullptr;
    if (!from) return;
    // The module wrote this header. Both buffers have the same room, so a false state_bytes puts the copy in the
    // other buffer and writes outside neither.
    ClockworkCopyHeader header {};
    if (made >= sizeof header) std::memcpy(&header, from, sizeof header);
    const bool state = header.state_bytes != 0;
    if (k.lock.test_and_set(std::memory_order_acquire)) {
        k.wanted.store(true, std::memory_order_release);
        return;
    }
    if (made <= k.room) {
        std::memcpy(state ? k.state : k.data, from, made);
        (state ? k.stateBytes : k.bytes) = made;
        k.latestHasState = state;
    }
    k.lock.clear(std::memory_order_release);
}

// Passes queued client messages to the module's clockwork_client_send() until the module's ring is full. The
// rest stay in c->in for the next block.
// Sets the module's memory size to the end of the assets lane, which clockwork_client_grow_assets() may have
// raised since the last call. The engine measures the lane from its base to the end of the memory when a client
// commits an asset (audio_processor.cpp), so it needs no other word of the growth. Returns the lane's size.
uint32_t show_assets(ClockworkCore* c) {
    const uint32_t bytes = c->assetsBytes.load(std::memory_order_acquire);
    clockwork_sandbox_publish(c->module, static_cast<uint64_t>(c->assetsAt) + bytes);
    return bytes;
}

void take_in(ClockworkCore* c) {
    Queued m;
    while (c->in.peek(m)) {
        if (m.length > c->sendBytes || !into(c, c->sendAt, m.bytes, m.length)) {
            c->dropped.fetch_add(1, std::memory_order_relaxed);
            c->in.drop();
            continue;
        }
        const uint32_t status = w2c_clockwork_clockwork_client_send(c->inside, c->client, c->sendAt, m.length, m.token);
        if (status == CLOCKWORK_E_FULL) return;
        if (status != CLOCKWORK_OK) c->dropped.fetch_add(1, std::memory_order_relaxed);
        c->in.drop();
    }
}

// Moves the module's replies to c->out while c->out has room for the longest message it takes. That is longer
// than any reply: a reply is at most half of the module's out ring, which is smaller than c->out. (The engine's
// max_message_bytes is the bound for messages sent to it, not for its replies.)
// Returns true if it moved any.
bool give_out(ClockworkCore* c) {
    bool any = false;
    for (uint32_t n = 0; n < 256 && c->out.fits(c->out.max()); n++) {
        if (w2c_clockwork_clockwork_client_poll(c->inside, c->client, c->pollAt, 1) != 1) break;
        ModuleMessage m;
        if (!out_of(c, c->pollAt, m)) break;
        const uint8_t* bytes = static_cast<const uint8_t*>(at(c, m.bytes, m.length));
        if (!bytes || m.length > c->out.max()) continue;   // bad offset from the module, or too long for c->out: drop it
        if (const ClockworkControlSide* side = c->side.load(std::memory_order_acquire)) {
            // A request the module forwarded to the host: "#bundle", an 8-byte timetag, a 4-byte size, the request.
            uint32_t n = 0;
            if (m.length > 20 && std::memcmp(bytes, "#bundle", 8) == 0) {
                n = static_cast<uint32_t>(bytes[16]) << 24 | static_cast<uint32_t>(bytes[17]) << 16
                  | static_cast<uint32_t>(bytes[18]) << 8 | bytes[19];
                if (n == 0 || n > m.length - 20) n = 0;
            }
            if (n) {
                const uint8_t* verb = bytes + 20;
                const DrainCallCtx call { m.token, {}, {} };
                if (!side->offer(side->ctx, &call, verb, n)) {
                    // Queue the rejection on c->out, which only this thread writes. c->outside is shared with host
                    // threads behind a spin lock, and the audio thread must not wait for it.
                    struct Refusal { ClockworkCore* core; uint32_t token; uint64_t ntp; bool queued; } refusal { c, m.token, m.ntp, false };
                    clockwork_sys_refuse(verb, n, CLOCKWORK_REFUSED_UNKNOWN, arenaInstanceGeneration(&c->header),
                                         [&refusal](const uint8_t* d, uint32_t len) {
                                             refusal.queued = refusal.core->out.put(d, len, refusal.token, refusal.ntp) || refusal.queued;
                                         });
                    any = any || refusal.queued;
                }
                continue;
            }
        }
        c->out.put(bytes, m.length, m.token, m.ntp);
        any = true;
    }
    return any;
}

// Allocates `bytes` of scratch in the module's heap with clockwork_worklet_alloc(), as the web worklet does.
uint32_t alloc_scratch(ClockworkCore* c, uint32_t bytes) {
    const uint32_t p = w2c_clockwork_clockwork_worklet_alloc(c->inside, bytes);
    void* room = p ? at(c, p, bytes) : nullptr;
    if (!room) return 0;
    std::memset(room, 0, bytes);
    return p;
}

void read_boot_error(ClockworkCore* c) {
    const uint32_t why = w2c_clockwork_clockwork_boot_error(c->inside, c->core);
    c->bootError[0] = 0;
    if (why) clockwork_sandbox_text(c->module, why, c->bootError, sizeof c->bootError);
}

}  // namespace

namespace clockwork::sandbox {

ClockworkCore* core_of(const void* base) {
    std::lock_guard<std::mutex> hold(gCoresLock);
    for (ClockworkCore* c : gCores)
        if (base == &c->header) return c;
    return nullptr;
}

void queue_outside(ClockworkCore* core, const uint8_t* osc, uint32_t length, uint32_t token) {
    if (core->outside.put(osc, length, token, core->blockNtp.load(std::memory_order_relaxed))) clockwork::bump(core->said);
}

}  // namespace clockwork::sandbox

extern "C" {

// ── Core lifetime (clockwork_core.h) ─────────────────────────────────────

ClockworkCore* clockwork_core_new(ClockworkStatus* status) {
    ClockworkCore* c = new (std::nothrow) ClockworkCore;
    if (c) c->module = clockwork_sandbox_module_new(line, c);
    if (!c || !c->module) {
        delete c;
        if (status) *status = CLOCKWORK_E_NOMEM;
        return nullptr;
    }
    c->inside = clockwork_sandbox_instance(c->module);
    c->control = new (std::nothrow) ClockworkCore::ControlRing();
    c->copy.room = 4u << 20;
    c->copy.data = new (std::nothrow) uint8_t[c->copy.room];
    c->copy.state = new (std::nothrow) uint8_t[c->copy.room];
    if (!c->copy.data || !c->copy.state) c->copy.room = 0;
    {
        std::lock_guard<std::mutex> hold(gCoresLock);
        gCores.push_back(c);
    }
    if (status) *status = CLOCKWORK_OK;
    return c;
}

void clockwork_core_close(ClockworkCore* c) {
    if (!c) return;
    c->closing.store(true, std::memory_order_release);
    clockwork::bump(c->said);   // wake threads in clockwork_egress_wait() so they see `closing`
    while (c->holds.load(std::memory_order_acquire) != 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    {
        std::lock_guard<std::mutex> hold(gCoresLock);
        gCores.erase(std::remove(gCores.begin(), gCores.end(), c), gCores.end());
    }
    if (c->core) {
        auto close = [&]() { w2c_clockwork_clockwork_core_close(c->inside, c->core); };
        enter(c, close);
    }
    clockwork_sandbox_module_free(c->module);
    delete[] c->copy.data;
    delete[] c->copy.state;
    delete[] c->metrics;
    delete c->control;
    delete c;
}

bool clockwork_core_live(const ClockworkCore* c) {
    return c && c->laidOut && !c->closing.load(std::memory_order_acquire) && !c->trapped.load(std::memory_order_acquire);
}
bool clockwork_core_closing(const ClockworkCore* c) { return !c || c->closing.load(std::memory_order_acquire); }

// clockwork_sandbox_stopped() is read only after `trapped` is set, which is after the trap message was written.
const char* clockwork_core_fault(ClockworkCore* c) {
    return c && c->trapped.load(std::memory_order_acquire) ? clockwork_sandbox_stopped(c->module) : nullptr;
}
void clockwork_core_test_trap(ClockworkCore* c) {
    if (c) c->trapNext.store(true, std::memory_order_release);
}

bool clockwork_core_hold(const ClockworkCore* core) {
    ClockworkCore* c = const_cast<ClockworkCore*>(core);
    if (!c) return false;
    c->holds.fetch_add(1, std::memory_order_acq_rel);
    if (!c->closing.load(std::memory_order_acquire)) return true;
    c->holds.fetch_sub(1, std::memory_order_acq_rel);
    return false;
}
void clockwork_core_unhold(const ClockworkCore* core) {
    if (core) const_cast<ClockworkCore*>(core)->holds.fetch_sub(1, std::memory_order_acq_rel);
}

void clockwork_core_said_bump(const ClockworkCore* core) {
    if (core) clockwork::bump(const_cast<ClockworkCore*>(core)->said);
}
uint32_t clockwork_core_said_value(const ClockworkCore* core) {
    return core ? core->said.value.load(std::memory_order_acquire) : 0;
}
ClockworkCore* clockwork_core_of_memory(const void* at_) { return clockwork::sandbox::core_of(at_); }

// ── Layout and boot (lanes/lanes.h) ──────────────────────────────────────

// The module's arena layout is fixed when the module is built (the web build's sizes), so the profile is stored
// but not applied. This still returns success, because clockwork_embed_attach() fails when a profile is refused.
const char* clockwork_set_profile(ClockworkCore* c, const ClockworkProfile* profile) {
    if (!c || !profile || profile->struct_bytes < sizeof(ClockworkProfile)) return "invalid profile";
    c->profile = *profile;
    c->profiled = true;
    return nullptr;
}

// The guest memory, assets and returns pointers are ignored: all three live in module memory, laid out below.
// Only the sizes are used.
void clockwork_init(ClockworkCore* c, double sample_rate, uint32_t block_size, uint32_t input_channels,
                    uint32_t output_channels, uint32_t verbosity, void*, uint32_t, const void* guest_config,
                    uint32_t guest_config_bytes, uint32_t arena_bytes, const void*, uint32_t assets_bytes, void*,
                    uint32_t returns_bytes) {
    if (!c) return;
    auto boot = [&]() {
        w2c_clockwork* m = c->inside;
        if (!c->smallAt) c->smallAt = alloc_scratch(c, ClockworkCore::kSmall);
        if (!c->smallAt) return;
        uint32_t configAt = 0;
        if (guest_config && guest_config_bytes) {
            if (guest_config_bytes > ClockworkCore::kSmall || !into(c, c->smallAt, guest_config, guest_config_bytes)) return;
            configAt = c->smallAt;
        }
        if (!c->laidOut) {
            // Module memory layout, the same as js/memory_layout.js computes for the web build: the module's heap,
            // then the engine memory (the arena plus the guest's two memory spans), then the returns lane, then
            // the assets lane at the top. The engine memory is the build's arena size plus the guest's memory for
            // these options (dsp_memory_bytes and dsp_memory_bulk_bytes).
            const uint32_t heap = CLOCKWORK_MODULE_RETURNS_OFFSET - CLOCKWORK_MODULE_ARENA_BYTES;
            const uint64_t fast = w2c_clockwork_dsp_memory_bytes(m, configAt, configAt ? guest_config_bytes : 0);
            const uint64_t bulk = w2c_clockwork_dsp_memory_bulk_bytes(m, configAt, configAt ? guest_config_bytes : 0);
            const uint64_t engine = std::max<uint64_t>(arena_bytes, CLOCKWORK_MODULE_ARENA_BYTES) + fast + bulk;
            const uint64_t page = 65536;
            const uint64_t returnsAt = (heap + engine + page - 1) / page * page;
            const uint64_t assetsAt = returnsAt + (returns_bytes + page - 1) / page * page;
            const uint64_t end = assetsAt + std::max<uint32_t>(assets_bytes, CLOCKWORK_MODULE_ASSETS_BYTES);
            if (end > CLOCKWORK_MODULE_MAX_BYTES) {
                std::snprintf(c->bootError, sizeof c->bootError,
                              "sandbox module needs %llu bytes of memory (%llu for the guest), more than its limit of %llu",
                              static_cast<unsigned long long>(end), static_cast<unsigned long long>(fast + bulk),
                              static_cast<unsigned long long>(CLOCKWORK_MODULE_MAX_BYTES));
                return;
            }
            const uint64_t have = clockwork_sandbox_memory_bytes(c->module);
            if (end > have && !clockwork_sandbox_grow(c->module, end - have, nullptr)) {
                std::snprintf(c->bootError, sizeof c->bootError, "sandbox module memory could not grow to %llu bytes",
                              static_cast<unsigned long long>(end));
                return;
            }
            c->engineBytes = static_cast<uint32_t>(returnsAt - heap);
            c->returnsAt = static_cast<uint32_t>(returnsAt);
            c->returnsBytes = returns_bytes;
            c->assetsAt = static_cast<uint32_t>(assetsAt);
            c->assetsBytes.store(static_cast<uint32_t>(end - assetsAt), std::memory_order_release);
            if (!w2c_clockwork_clockwork_memory_claim(m, c->engineBytes)) {
                std::snprintf(c->bootError, sizeof c->bootError, "sandbox module: clockwork_memory_claim() failed");
                return;
            }
            c->arena = w2c_clockwork_get_arena_base(m);
            c->core = w2c_clockwork_clockwork_core_held(m);
            if (!c->core) c->core = w2c_clockwork_clockwork_core_new(m, 0);
            c->timeAt = alloc_scratch(c, sizeof(ClockworkBlockTime));
            c->pollAt = alloc_scratch(c, sizeof(ModuleMessage));
            if (!c->core || !c->timeAt || !c->pollAt) {
                std::snprintf(c->bootError, sizeof c->bootError, "sandbox module: could not create the core or allocate scratch");
                return;
            }
            c->laidOut = true;
        }
        const uint32_t assetsBytes = show_assets(c);
        w2c_clockwork_clockwork_init(m, c->core, sample_rate, block_size, input_channels, output_channels, verbosity,
                                     0, 0, configAt, configAt ? guest_config_bytes : 0, c->engineBytes,
                                     c->assetsAt, assetsBytes, c->returnsBytes ? c->returnsAt : 0, c->returnsBytes);
        read_boot_error(c);
        if (c->bootError[0]) return;
        // Forward unanswered requests to the host only while a control side is set (sandbox_control.cpp). Without
        // one the module rejects them itself, like a native core. Set this in every clockwork_init(): a
        // reconfigure to another sample rate initialises the core again, which resets forwarding to off.
        w2c_clockwork_clockwork_host_forward(m, c->core, c->side.load(std::memory_order_acquire) ? 1u : 0u);

        // Keep a copy of the arena header and open the module client that clockwork_tick() sends and polls with.
        const void* header = at(c, c->arena, sizeof(ClockworkArenaHeader));
        if (!header) return;
        std::memcpy(&c->header, header, sizeof c->header);
        if (!c->metrics) {
            const ClockworkArenaEntry* e = clockwork_arena_find(&c->header, CLOCKWORK_ARENA_CLOCKWORK_METRICS);
            if (e && e->bytes >= 4 && e->bytes <= (1u << 20) && at(c, static_cast<uint64_t>(c->arena) + e->offset, e->bytes)) {
                c->metricsAt = c->arena + e->offset;
                c->metricsWords = e->bytes / 4;
                c->metrics = new (std::nothrow) std::atomic<uint32_t>[c->metricsWords]();
            }
        }
        if (!c->client) {
            c->client = w2c_clockwork_clockwork_client_open_memory(m, c->arena, c->header.arena_bytes, c->smallAt);
            if (!c->client) {
                std::snprintf(c->bootError, sizeof c->bootError, "sandbox module: clockwork_client_open_memory() failed");
                return;
            }
        }
        ClockworkClientInfo info {};
        info.struct_bytes = sizeof info;
        if (into(c, c->smallAt, &info, sizeof info)
            && w2c_clockwork_clockwork_client_info(m, c->client, c->smallAt) == CLOCKWORK_OK)
            out_of(c, c->smallAt, info);
        info.struct_bytes = sizeof info;
        info.max_message_bytes = std::min<uint32_t>(info.max_message_bytes, c->in.max());
        c->info = info;
        if (!c->sendAt) {
            c->sendBytes = info.max_message_bytes;
            c->sendAt = alloc_scratch(c, c->sendBytes);
            if (!c->sendAt) c->sendBytes = 0;
        }
        copy_clock(c);
        copy_metrics(c);
        // Make the first copy now, with STATE: that is what a reader requests first, and it can request it before
        // the host has rendered a block.
        c->copy.parts = CLOCKWORK_COPY_STATE;
        c->copy.count = 0;
        c->copy.wanted.store(true, std::memory_order_release);
        make_copy(c);
    };
    c->rate = sample_rate;
    c->inChannels = input_channels;
    c->outChannels = output_channels;
    if (!enter(c, boot) && !c->bootError[0])
        std::snprintf(c->bootError, sizeof c->bootError, "sandbox module trapped during boot: %s", clockwork_sandbox_stopped(c->module));
    c->block = clockwork_block_size(c);
}

const char* clockwork_boot_error(ClockworkCore* c) {
    if (!c) return "no core";
    if (c->bootError[0]) return c->bootError;
    return clockwork_sandbox_stopped(c->module);
}

uint32_t clockwork_block_size(ClockworkCore* c) {
    uint32_t n = 0;
    if (!c || !c->core) return 0;
    auto ask = [&]() { n = w2c_clockwork_clockwork_block_size(c->inside, c->core); };
    enter(c, ask);
    return n <= 8192 ? n : 0;
}
double clockwork_sample_rate(ClockworkCore* c) {
    double rate = 0;
    if (!c || !c->core) return 0;
    auto ask = [&]() { rate = w2c_clockwork_clockwork_sample_rate(c->inside, c->core); };
    enter(c, ask);
    return rate;
}

const ClockworkArenaHeader* clockwork_arena_header(ClockworkCore* c) { return c && c->laidOut ? &c->header : nullptr; }
void* clockwork_lanes_base(ClockworkCore* c) { return c && c->laidOut ? &c->header : nullptr; }

// ── Clock and host transport (lanes/lanes.h) ─────────────────────────────

bool clockwork_audio_starts(ClockworkCore* c, double wall_ntp, double monotonic_secs) {
    uint32_t ok = 0;
    if (!c || !c->core) return false;
    auto call = [&]() { ok = w2c_clockwork_clockwork_audio_starts(c->inside, c->core, wall_ntp, monotonic_secs); };
    enter(c, call);
    return ok != 0;
}
void clockwork_clock_counts_from(ClockworkCore* c, double origin) {
    if (!c || !c->core) return;
    auto call = [&]() { w2c_clockwork_clockwork_clock_counts_from(c->inside, c->core, origin); };
    enter(c, call);
}
bool clockwork_clock_read(ClockworkCore* c, ClockworkHostTimeline* out) {
    uint32_t ok = 0;
    if (!c || !c->core || !out) return false;
    auto ask = [&]() {
        ok = w2c_clockwork_clockwork_clock_read(c->inside, c->core, c->smallAt);
        if (ok && !out_of(c, c->smallAt, *out)) ok = 0;
    };
    enter(c, ask);
    return ok != 0;
}
bool clockwork_clock_follow(ClockworkCore* c, const ClockworkHostTimeline* to) {
    uint32_t ok = 0;
    if (!c || !c->core || !to) return false;
    auto call = [&]() {
        if (into(c, c->smallAt, to, sizeof *to)) ok = w2c_clockwork_clockwork_clock_follow(c->inside, c->core, c->smallAt);
    };
    enter(c, call);
    return ok != 0;
}
bool clockwork_host_tempo(ClockworkCore* c, double bpm, uint64_t frame) {
    uint32_t ok = 0;
    if (!c || !c->core) return false;
    auto call = [&]() { ok = w2c_clockwork_clockwork_host_tempo(c->inside, c->core, bpm, frame); };
    enter(c, call);
    return ok != 0;
}
bool clockwork_host_meter(ClockworkCore* c, int32_t num, int32_t den, uint64_t frame) {
    uint32_t ok = 0;
    if (!c || !c->core) return false;
    auto call = [&]() { ok = w2c_clockwork_clockwork_host_meter(c->inside, c->core, static_cast<uint32_t>(num), static_cast<uint32_t>(den), frame); };
    enter(c, call);
    return ok != 0;
}
bool clockwork_host_meter_valid(ClockworkCore* c, int32_t num, int32_t den) {
    uint32_t ok = 0;
    if (!c || !c->core) return false;
    auto ask = [&]() { ok = w2c_clockwork_clockwork_host_meter_valid(c->inside, c->core, static_cast<uint32_t>(num), static_cast<uint32_t>(den)); };
    enter(c, ask);
    return ok != 0;
}
bool clockwork_host_playing(ClockworkCore* c, bool playing, uint64_t frame) {
    uint32_t ok = 0;
    if (!c || !c->core) return false;
    auto call = [&]() { ok = w2c_clockwork_clockwork_host_playing(c->inside, c->core, playing ? 1u : 0u, frame); };
    enter(c, call);
    return ok != 0;
}
bool clockwork_host_beat(ClockworkCore* c, double beat, uint32_t how, uint64_t frame) {
    uint32_t ok = 0;
    if (!c || !c->core) return false;
    auto call = [&]() { ok = w2c_clockwork_clockwork_host_beat(c->inside, c->core, beat, how, frame); };
    enter(c, call);
    return ok != 0;
}

// ── Host MIDI (lanes/lanes.h) ────────────────────────────────────────────

bool clockwork_host_midi_ports(ClockworkCore* c, const char* in, const char* out) {
    uint32_t ok = 0;
    if (!c || !c->core) return false;
    auto call = [&]() {
        uint32_t inAt = 0, outAt = 0;
        if (in) {
            const size_t n = std::strlen(in) + 1;
            if (n > 64 || !into(c, c->smallAt, in, static_cast<uint32_t>(n))) return;
            inAt = c->smallAt;
        }
        if (out) {
            const size_t n = std::strlen(out) + 1;
            if (n > 64 || !into(c, c->smallAt + 64, out, static_cast<uint32_t>(n))) return;
            outAt = c->smallAt + 64;
        }
        ok = w2c_clockwork_clockwork_host_midi_ports(c->inside, c->core, inAt, outAt);
    };
    enter(c, call);
    return ok != 0;
}
bool clockwork_host_midi_in(ClockworkCore* c, const uint8_t* bytes, uint32_t length, uint64_t frame) {
    uint32_t ok = 0;
    if (!c || !c->core || !bytes || length > 3) return false;
    auto call = [&]() {
        if (!into(c, c->smallAt, bytes, length)) return;
        ok = w2c_clockwork_clockwork_host_midi_in(c->inside, c->core, c->smallAt, length, frame);
    };
    enter(c, call);
    return ok != 0;
}
// Copies the module's MIDI out events into a host-side array and points *events at it. The array is valid until
// the next call.
uint32_t clockwork_host_midi_out(ClockworkCore* c, const ClockworkHostMidi** events) {
    static constexpr uint32_t kMost = 256;
    static thread_local ClockworkHostMidi kept[kMost];
    uint32_t count = 0;
    if (events) *events = kept;
    if (!c || !c->core) return 0;
    auto ask = [&]() {
        const uint32_t n = w2c_clockwork_clockwork_host_midi_out(c->inside, c->core, c->smallAt);
        uint32_t where = 0;
        if (!n || n > kMost || !out_of(c, c->smallAt, where)) return;
        const void* from = at(c, where, static_cast<uint64_t>(n) * sizeof(ClockworkHostMidi));
        if (!from) return;
        std::memcpy(kept, from, n * sizeof(ClockworkHostMidi));
        count = n;
    };
    enter(c, ask);
    return count;
}
bool clockwork_host_midi_stats(ClockworkCore* c, ClockworkHostMidiStats* stats) {
    uint32_t ok = 0;
    if (!c || !c->core || !stats) return false;
    auto ask = [&]() {
        ok = w2c_clockwork_clockwork_host_midi_stats(c->inside, c->core, c->smallAt);
        if (ok && !out_of(c, c->smallAt, *stats)) ok = 0;
    };
    enter(c, ask);
    return ok != 0;
}

// ── Rendering a block (lanes/lanes.h) ────────────────────────────────────

// The module's input and output staging buffers, as pointers into module memory. Audio thread only; valid until
// the next call.
float* clockwork_audio_in(ClockworkCore* c) {
    uint32_t where = 0;
    if (!c || !c->core) return nullptr;
    auto ask = [&]() { where = w2c_clockwork_clockwork_audio_in(c->inside, c->core); };
    if (!enter(c, ask) || !where) return nullptr;
    return static_cast<float*>(at(c, where, static_cast<uint64_t>(c->block) * c->inChannels * sizeof(float)));
}
const float* clockwork_audio_out(ClockworkCore* c) {
    uint32_t where = 0;
    if (!c || !c->core) return nullptr;
    auto ask = [&]() { where = w2c_clockwork_clockwork_audio_out(c->inside, c->core); };
    if (!enter(c, ask) || !where) return nullptr;
    return static_cast<const float*>(at(c, where, static_cast<uint64_t>(c->block) * c->outChannels * sizeof(float)));
}

// Renders one block. Around the module's clockwork_tick() it does the same work as the web worklet without
// SharedArrayBuffer: take_in() before the block, then give_out() and the copies clients read after it.
ClockworkTick clockwork_tick(ClockworkCore* c, ClockworkBlockTime* time, uint32_t out_channels, uint32_t in_channels) {
    uint32_t tick = CLOCKWORK_TICK_NONE;
    if (!c || !c->client || !time) return CLOCKWORK_TICK_NONE;
    bool replies = false;
    auto block = [&]() {
        // clockwork_core_test_trap(): call the module's clockwork_client_send() with a message pointer beyond the
        // end of its memory. The generated C range-checks the read and traps (WASM_RT_TRAP_OOB).
        if (c->trapNext.exchange(false, std::memory_order_acq_rel))
            w2c_clockwork_clockwork_client_send(c->inside, c->client, 0xFFFFFF00u, 256, 0);
        show_assets(c);
        take_in(c);
        if (!into(c, c->timeAt, time, sizeof *time)) return;
        tick = w2c_clockwork_clockwork_tick(c->inside, c->core, c->timeAt, out_channels, in_channels);
        out_of(c, c->timeAt, *time);
        time->struct_bytes = sizeof *time;
        c->blockNtp.store(clockwork::Timetag::fromNtpSeconds(time->block_ntp).ntp(), std::memory_order_relaxed);
        replies = give_out(c);
        copy_clock(c);
        copy_metrics(c);
        make_copy(c);
        // Copy the guest generation from the module's arena header into c->header, where rejections made outside
        // the module (clockwork_sys_refuse) read it.
        if (const void* word = at(c, static_cast<uint64_t>(c->arena) + offsetof(ClockworkArenaHeader, generation), 4)) {
            uint32_t generation;
            std::memcpy(&generation, word, 4);
            arenaGenerationWord(&c->header).store(generation, std::memory_order_release);
        }
    };
    if (!enter(c, block)) {
        // The module trapped. It renders silence from now on. Queue one message for the clients.
        if (!c->stoppedLogged) {
            c->stoppedLogged = 1;
            // Queue it on c->out: only this thread writes that queue (see give_out).
            char text[240], pkt[320] = {};
            const int n = std::snprintf(text, sizeof text, "sandbox module trapped: %s", clockwork_sandbox_stopped(c->module));
            const uint32_t len = n < 0 ? 0u : std::min<uint32_t>(static_cast<uint32_t>(n), sizeof text - 1);
            const uint32_t bytes = clockwork::buildDebugOsc(pkt, text, len);
            if (c->out.put(reinterpret_cast<const uint8_t*>(pkt), bytes, 0, c->blockNtp.load(std::memory_order_relaxed))) clockwork::bump(c->said);
        }
        return CLOCKWORK_TICK_NONE;
    }
    if (replies) clockwork::bump(c->said);
    return tick == CLOCKWORK_TICK_RENDERED ? CLOCKWORK_TICK_RENDERED : tick == CLOCKWORK_TICK_BUSY ? CLOCKWORK_TICK_BUSY : CLOCKWORK_TICK_NONE;
}

// ── Messages to clients from host threads (lanes/lanes_internal.h, clockwork_config.h) ──

// No-ops: clockwork_client_poll() always reads both queues, so there is no drained state to track.
void clockwork_egress_nrt_drained(ClockworkCore*, bool) {}
void clockwork_egress_nrt_room_made(ClockworkCore*) {}

int clockwork_egress_wait(ClockworkCore* c, uint32_t* seen, uint32_t timeout_ms) {
    if (!c || !seen || clockwork_core_closing(c)) return -1;
    const uint32_t old = *seen;
    bool moved = c->said.value.load(std::memory_order_acquire) != old;
    if (!moved) {
        if (timeout_ms == 0xFFFFFFFFu) {
            clockwork::wait(c->said, old);
            moved = true;
        } else {
            moved = clockwork::wait_until(c->said, old, clockwork::WaitClock::now() + std::chrono::milliseconds(timeout_ms));
        }
    }
    *seen = c->said.value.load(std::memory_order_acquire);
    if (clockwork_core_closing(c)) return -1;
    return moved || *seen != old ? 1 : 0;
}
void clockwork_egress_wake(ClockworkCore* c) {
    if (c) clockwork::bump(c->said);
}

// Formats a log line as a /clockwork/debug message (osc_debug.h) and queues it on c->outside. For host threads.
int clockwork_log(struct ClockworkCore* c, const char* fmt, ...) {
    if (!c || !fmt) return 0;
    char text[961];
    va_list args;
    va_start(args, fmt);
    const int n = std::vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    if (n < 0) return 0;
    const uint32_t len = std::min<uint32_t>(static_cast<uint32_t>(n), 960);
    char pkt[1024] = {};
    const uint32_t bytes = clockwork::buildDebugOsc(pkt, text, len);
    clockwork::sandbox::queue_outside(c, reinterpret_cast<const uint8_t*>(pkt), bytes, 0);
    return static_cast<int>(len);
}

}  // extern "C"
