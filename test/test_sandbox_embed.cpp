// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//
// Tests of the embed API (clockwork_embed.h, clockwork_client.h) on a
// sandboxed core (src/sandbox). They cover the same behaviour test_embed.cpp
// covers for a native core, and are built into a binary that links
// clockwork_sandboxed and no native core.
#include <catch2/catch_test_macros.hpp>

#include "OscTestUtils.h"
#include "ControlRing.h"
#include "IngressCallCtx.h"
#include "RingReader.h"
#include "lanes/lanes.h"
#include "lanes/lanes_internal.h"
#include "clockwork_clock_state.h"   // SC_FLAG_HOST_TIMELINE
#include "clockwork_config.h"   // clockwork_log
#include "clockwork_arena.h"
#include "clockwork_embed.h"
#include "dsp_api.h"   // CLOCKWORK_ASSET_RAW
#include "sandbox_imports.h"

#include <atomic>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// Defined in src/sandbox/sandbox_imports.c. wasm2c declares it in the generated module header, which tests don't include.
extern "C" uint32_t w2c_wasi__snapshot__preview1_fd_write(struct w2c_wasi__snapshot__preview1* w, uint32_t fd,
                                                          uint32_t iov, uint32_t count, uint32_t written);

namespace {

constexpr double   kRate  = 48000.0;
constexpr uint32_t kBlock = 64;

ClockworkEmbedConfig config() {
    ClockworkEmbedConfig c {};
    c.struct_bytes      = sizeof c;
    c.sample_rate       = kRate;
    c.block_size        = kBlock;
    c.input_channels    = 2;
    c.output_channels   = 2;
    c.max_render_frames = 1024;
    return c;
}

struct Handle {
    explicit Handle(ClockworkEmbedConfig with = config()) : cfg(with) { h = clockwork_embed_attach(&cfg, &st); }
    ~Handle() { clockwork_embed_close(h); }
    ClockworkEmbedConfig cfg;
    ClockworkEmbed* h = nullptr;
    ClockworkStatus st = CLOCKWORK_OK;
};

// Polls until the reply to `token` at `address` arrives. If none does, reports the messages it received instead.
bool takeReply(ClockworkClient* c, uint32_t token, const std::string& address) {
    ClockworkClientMessage m[64];
    std::string passed;
    for (uint32_t n; (n = clockwork_client_poll(c, m, 64)) > 0;)
        for (uint32_t i = 0; i < n; ++i) {
            const auto a = osc_test::parseAddress(m[i].bytes, m[i].length);
            if (a == address && m[i].token == token) return true;
            passed += a + " (" + std::to_string(m[i].token) + ") ";
        }
    UNSCOPED_INFO("no " << address << " with token " << token << "; received: " << passed);
    return false;
}

struct Output { std::vector<float> l, r; };

// Renders `frames` frames with clockwork_embed_render(), `chunk` frames per call.
Output render(ClockworkEmbed* h, uint32_t frames, uint32_t chunk) {
    Output o;
    o.l.resize(frames);
    o.r.resize(frames);
    for (uint32_t at = 0; at < frames;) {
        const uint32_t n = std::min(chunk, frames - at);
        float* out[2] = { o.l.data() + at, o.r.data() + at };
        REQUIRE(clockwork_embed_render(h, out, 2, nullptr, 0, n) == n);
        at += n;
    }
    return o;
}

float peak(const std::vector<float>& v) {
    float p = 0.0f;
    for (float x : v) p = std::max(p, std::fabs(x));
    return p;
}

// The first queued reply at `address`. Its address is empty if there is none.
osc_test::ParsedReply replyAt(ClockworkClient* c, const std::string& address) {
    ClockworkClientMessage m[64];
    for (uint32_t n; (n = clockwork_client_poll(c, m, 64)) > 0;)
        for (uint32_t i = 0; i < n; ++i) {
            auto p = osc_test::parseReply(m[i].bytes, m[i].length);
            if (p.address == address) return p;
        }
    return {};
}

ClockworkRegion assetsOf(ClockworkClient* c) {
    ClockworkRegion lane {};
    REQUIRE(clockwork_client_region(c, CLOCKWORK_REGION_ASSETS, &lane) == CLOCKWORK_OK);
    return lane;
}

// Writes a pattern to `n` bytes of the assets area at `offset` and returns the checksum the dummy guest computes
// for them (FNV-1a).
uint32_t fill(const ClockworkRegion& lane, uint32_t offset, uint32_t n, uint32_t seed) {
    auto* bytes = static_cast<uint8_t*>(lane.base) + offset;
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; ++i) {
        bytes[i] = static_cast<uint8_t>((i * 7) ^ seed);
        h ^= bytes[i];
        h *= 16777619u;
    }
    return h;
}

// /clockwork/asset/commit for `n` raw bytes of the assets area at `offset`.
osc_test::Packet commitRaw(int32_t id, uint32_t offset, uint32_t n) {
    osc_test::Builder b;
    auto& s = b.begin("/clockwork/asset/commit");
    s << id << static_cast<int32_t>(CLOCKWORK_ASSET_RAW) << static_cast<int32_t>(offset) << static_cast<int32_t>(n)
      << int32_t(0) << int32_t(0) << 0.f;
    return b.end();
}

}  // namespace

TEST_CASE("sandbox: attach returns the configured rate and block size, and /dummy/ping is answered with its token", "[sandbox]") {
    Handle e;
    REQUIRE(e.h != nullptr);
    CHECK(e.st == CLOCKWORK_OK);
    CHECK(clockwork_embed_sample_rate(e.h) == kRate);
    ClockworkClient* c = clockwork_embed_client(e.h);
    REQUIRE(c != nullptr);
    ClockworkClientInfo info {};
    info.struct_bytes = sizeof info;
    REQUIRE(clockwork_client_info(c, &info) == CLOCKWORK_OK);
    CHECK(clockwork_embed_block_size(e.h) == info.block_frames);
    CHECK(info.sample_rate == kRate);

    // Send /dummy/ping, render one block, then expect /dummy/pong with the same token.
    const auto ping = osc_test::message("/dummy/ping");
    REQUIRE(clockwork_client_send(c, ping.ptr(), ping.size(), 0x5a5a) == CLOCKWORK_OK);
    render(e.h, 64, 64);
    CHECK(takeReply(c, 0x5a5a, "/dummy/pong"));
}

TEST_CASE("sandbox: two attached engines each reply only to their own client", "[sandbox]") {
    Handle a, b;
    REQUIRE(a.h != nullptr);
    REQUIRE(b.h != nullptr);
    ClockworkClient* ca = clockwork_embed_client(a.h);
    ClockworkClient* cb = clockwork_embed_client(b.h);
    ClockworkRegion ra {}, rb {};
    REQUIRE(clockwork_client_region(ca, CLOCKWORK_REGION_ASSETS, &ra) == CLOCKWORK_OK);
    REQUIRE(clockwork_client_region(cb, CLOCKWORK_REGION_ASSETS, &rb) == CLOCKWORK_OK);
    CHECK(ra.base != rb.base);

    // Each engine must reply only to the client attached to it.
    const auto ping = osc_test::message("/dummy/ping");
    REQUIRE(clockwork_client_send(ca, ping.ptr(), ping.size(), 0xa1) == CLOCKWORK_OK);
    REQUIRE(clockwork_client_send(cb, ping.ptr(), ping.size(), 0xb2) == CLOCKWORK_OK);
    const Output oa = render(a.h, 64, 64), ob = render(b.h, 64, 64);
    CHECK(takeReply(ca, 0xa1, "/dummy/pong"));
    CHECK(takeReply(cb, 0xb2, "/dummy/pong"));
    CHECK(oa.l == ob.l);
    CHECK(oa.r == ob.r);
}

TEST_CASE("sandbox: rendering 64 or 37 frames per call gives the same samples", "[sandbox]") {
    ClockworkEmbedConfig cfg = config();
    cfg.time_origin_ntp = 4000000000.0;   // with time_origin_ntp set the clock counts frames, so both runs get the same block times
    Handle a(cfg), b(cfg);
    REQUIRE(a.h != nullptr);
    REQUIRE(b.h != nullptr);
    const auto tone = osc_test::message("/dummy/tone");
    REQUIRE(clockwork_client_send(clockwork_embed_client(a.h), tone.ptr(), tone.size(), 1) == CLOCKWORK_OK);
    REQUIRE(clockwork_client_send(clockwork_embed_client(b.h), tone.ptr(), tone.size(), 1) == CLOCKWORK_OK);
    const Output whole = render(a.h, 64 * 20, 64);
    const Output odd = render(b.h, 64 * 20, 37);
    REQUIRE(peak(whole.l) > 0.0f);
    CHECK(whole.l == odd.l);
    CHECK(whole.r == odd.r);
}

TEST_CASE("sandbox: clockwork_embed_tempo changes the tempo in clockwork_client_clock, and a 4/3 meter returns E_ARG", "[sandbox]") {
    Handle e;
    REQUIRE(e.h != nullptr);
    ClockworkClient* c = clockwork_embed_client(e.h);
    render(e.h, 64, 64);
    ClockworkClientClock before {};
    before.struct_bytes = sizeof before;
    REQUIRE(clockwork_client_clock(c, &before) == CLOCKWORK_OK);
    CHECK((before.flags & SC_FLAG_HOST_TIMELINE) == 0u);

    REQUIRE(clockwork_embed_tempo(e.h, 137.0, 0) == CLOCKWORK_OK);
    CHECK(clockwork_embed_meter(e.h, 4, 3, 0) == CLOCKWORK_E_ARG);   // a denominator of 3 is rejected
    render(e.h, 128, 64);
    ClockworkClientClock after {};
    after.struct_bytes = sizeof after;
    REQUIRE(clockwork_client_clock(c, &after) == CLOCKWORK_OK);
    CHECK(after.bpm == 137.0);
    CHECK((after.flags & SC_FLAG_HOST_TIMELINE) != 0u);
}

TEST_CASE("sandbox: the ASSETS region has the configured size and every byte is writable", "[sandbox]") {
    ClockworkEmbedConfig cfg = config();
    cfg.assets_bytes = 48u << 20;
    Handle e(cfg);
    REQUIRE(e.h != nullptr);
    ClockworkRegion lane {};
    REQUIRE(clockwork_client_region(clockwork_embed_client(e.h), CLOCKWORK_REGION_ASSETS, &lane) == CLOCKWORK_OK);
    CHECK(lane.bytes == cfg.assets_bytes);
    CHECK(lane.writable == 1);
    auto* bytes = static_cast<uint8_t*>(lane.base);
    bytes[0] = 0x5a;
    bytes[lane.bytes - 1] = 0xa5;
    render(e.h, 64, 64);
    CHECK(bytes[0] == 0x5a);
    CHECK(bytes[lane.bytes - 1] == 0xa5);
}

constexpr uint32_t kPage = 65536;

TEST_CASE("sandbox: the assets area grows in place, and the guest reads an asset committed in the new part before any block", "[sandbox][assets-grow]") {
    Handle e;
    REQUIRE(e.h != nullptr);
    ClockworkClient* c = clockwork_embed_client(e.h);
    const ClockworkRegion before = assetsOf(c);
    const uint32_t old = fill(before, 4096, 1000, 0x5a);
    render(e.h, 64, 64);

    REQUIRE(clockwork_client_grow_assets(c, 1) == CLOCKWORK_OK);   // rounded up to a page
    const ClockworkRegion after = assetsOf(c);
    CHECK(after.base == before.base);
    CHECK(after.bytes == before.bytes + kPage);
    CHECK(after.writable == 1);

    // The new part is the caller's to write at once. No block has rendered since the area grew: the commit
    // below is delivered by the same clockwork_tick() that shows the engine the new pages.
    const uint32_t at = before.bytes + 100, n = 1000;
    const uint32_t sum = fill(after, at, n, 0xa5);
    const auto commit = commitRaw(7, at, n);
    REQUIRE(clockwork_client_send(c, commit.ptr(), commit.size(), 0) == CLOCKWORK_OK);
    const auto last = osc_test::message("/dummy/asset/last");
    REQUIRE(clockwork_client_send(c, last.ptr(), last.size(), 0) == CLOCKWORK_OK);
    render(e.h, 256, 64);

    ClockworkClientMessage m[64];
    osc_test::ParsedReply committed, seen;
    for (uint32_t got; (got = clockwork_client_poll(c, m, 64)) > 0;)
        for (uint32_t i = 0; i < got; ++i) {
            auto p = osc_test::parseReply(m[i].bytes, m[i].length);
            if (p.address == "/clockwork/asset/committed") committed = p;
            if (p.address == "/dummy/asset/last.reply") seen = p;
        }
    REQUIRE(committed.address == "/clockwork/asset/committed");
    CHECK(committed.argInt(0) == 7);
    REQUIRE(seen.argCount() == 7);
    CHECK(seen.argInt(0) == 7);
    CHECK(seen.argInt(2) == static_cast<int32_t>(n));
    CHECK(static_cast<uint32_t>(seen.argInt(6)) == sum);   // the guest read the bytes in the new pages

    // What was in the area before it grew is where it was.
    CHECK(fill(before, 4096, 1000, 0x5a) == old);
}

TEST_CASE("sandbox: an asset past the end of the assets area is refused, and accepted there once the area has grown", "[sandbox][assets-grow]") {
    Handle e;
    REQUIRE(e.h != nullptr);
    ClockworkClient* c = clockwork_embed_client(e.h);
    const uint32_t end = assetsOf(c).bytes;
    const auto commit = commitRaw(3, end, 64);

    REQUIRE(clockwork_client_send(c, commit.ptr(), commit.size(), 0) == CLOCKWORK_OK);
    render(e.h, 128, 64);
    CHECK(replyAt(c, "/clockwork/asset/refused").argInt(0) == 3);

    REQUIRE(clockwork_client_grow_assets(c, kPage) == CLOCKWORK_OK);
    fill(assetsOf(c), end, 64, 0x33);
    REQUIRE(clockwork_client_send(c, commit.ptr(), commit.size(), 0) == CLOCKWORK_OK);
    render(e.h, 128, 64);
    const auto ok = replyAt(c, "/clockwork/asset/committed");
    REQUIRE(ok.address == "/clockwork/asset/committed");
    CHECK(ok.argInt(0) == 3);
}

TEST_CASE("sandbox: growing the assets area past the module's memory limit returns E_TOO_BIG and the area keeps its size", "[sandbox][assets-grow]") {
    Handle e;
    REQUIRE(e.h != nullptr);
    ClockworkClient* c = clockwork_embed_client(e.h);
    const ClockworkRegion before = assetsOf(c);
    CHECK(clockwork_client_grow_assets(c, 0x7fffffffu) == CLOCKWORK_E_TOO_BIG);
    CHECK(clockwork_client_grow_assets(c, 0xffffffffu) == CLOCKWORK_E_TOO_BIG);
    CHECK(clockwork_client_grow_assets(c, 0) == CLOCKWORK_OK);
    CHECK(clockwork_client_grow_assets(nullptr, kPage) == CLOCKWORK_E_ARG);
    const ClockworkRegion after = assetsOf(c);
    CHECK(after.base == before.base);
    CHECK(after.bytes == before.bytes);
    // The area still grows after a refusal.
    REQUIRE(clockwork_client_grow_assets(c, kPage) == CLOCKWORK_OK);
    CHECK(assetsOf(c).bytes == before.bytes + kPage);
}

TEST_CASE("sandbox: the assets area grows from another thread while blocks render, and the guest reads every asset committed in a new part", "[sandbox][assets-grow]") {
    Handle e;
    REQUIRE(e.h != nullptr);
    ClockworkClient* c = clockwork_embed_client(e.h);
    constexpr int kGrows = 24;
    constexpr uint32_t kStep = 16 * kPage, kBytes = 4096;
    std::atomic<bool> done { false };
    std::atomic<int> grown { 0 }, sent { 0 };
    std::thread loader([&] {
        // Catch2's assertions are for the test's own thread, so this one counts and the test checks the counts.
        ClockworkRegion lane {};
        for (int k = 0; k < kGrows; ++k) {
            if (clockwork_client_region(c, CLOCKWORK_REGION_ASSETS, &lane) != CLOCKWORK_OK) break;
            const uint32_t end = lane.bytes;
            if (clockwork_client_grow_assets(c, kStep) != CLOCKWORK_OK) break;
            if (clockwork_client_region(c, CLOCKWORK_REGION_ASSETS, &lane) != CLOCKWORK_OK || lane.bytes != end + kStep) break;
            ++grown;
            // The last bytes of the new part.
            fill(lane, end + kStep - kBytes, kBytes, static_cast<uint32_t>(k));
            const auto commit = commitRaw(100 + k, end + kStep - kBytes, kBytes);
            if (clockwork_client_send(c, commit.ptr(), commit.size(), 0) == CLOCKWORK_OK) ++sent;
        }
        done.store(true);
    });
    int committed = 0, refused = 0;
    const auto take = [&] {
        ClockworkClientMessage m[64];
        for (uint32_t n; (n = clockwork_client_poll(c, m, 64)) > 0;)
            for (uint32_t i = 0; i < n; ++i) {
                const auto a = osc_test::parseAddress(m[i].bytes, m[i].length);
                if (a == "/clockwork/asset/committed") ++committed;
                if (a == "/clockwork/asset/refused") ++refused;
            }
    };
    while (!done.load()) { render(e.h, 64, 64); take(); }
    loader.join();
    render(e.h, 512, 64);
    take();
    CHECK(grown.load() == kGrows);
    CHECK(sent.load() == kGrows);
    CHECK(committed == kGrows);
    CHECK(refused == 0);
}

TEST_CASE("sandbox: clockwork_client_wait returns when a reply arrives", "[sandbox]") {
    Handle e;
    REQUIRE(e.h != nullptr);
    ClockworkClient* c = clockwork_embed_client(e.h);
    render(e.h, 64, 64);
    ClockworkClientMessage m[64];
    while (clockwork_client_poll(c, m, 64) > 0) {}
    uint32_t seen = 0;
    clockwork_client_wait(c, &seen, 0);
    CHECK(clockwork_client_wait(c, &seen, 20) == CLOCKWORK_E_TIMEOUT);

    std::atomic<int> answer { -1 };
    std::thread waiter([&] { answer = clockwork_client_wait(c, &seen, 5000); });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    const auto ping = osc_test::message("/dummy/ping");
    REQUIRE(clockwork_client_send(c, ping.ptr(), ping.size(), 3) == CLOCKWORK_OK);
    render(e.h, 64, 64);
    waiter.join();
    CHECK(answer == CLOCKWORK_OK);
    CHECK(takeReply(c, 3, "/dummy/pong"));
}

// The plugin's page draws from clockwork_client_copy(). It requests its first copy before any block has rendered,
// and that copy must contain the state, which has the arena's tables, or the page cannot start.
TEST_CASE("sandbox: the first clockwork_client_copy has the state, and later copies have the parts last requested", "[sandbox]") {
    Handle e;
    REQUIRE(e.h != nullptr);
    ClockworkClient* c = clockwork_embed_client(e.h);
    const uint32_t first = clockwork_client_copy_bytes(c, CLOCKWORK_COPY_STATE, nullptr, 0);
    REQUIRE(first >= sizeof(ClockworkCopyHeader) + sizeof(ClockworkCopyState));
    std::vector<uint8_t> bytes(first);
    REQUIRE(clockwork_client_copy(c, CLOCKWORK_COPY_STATE, nullptr, 0, bytes.data(), first) == first);
    ClockworkCopyHeader header {};
    std::memcpy(&header, bytes.data(), sizeof header);
    CHECK(header.magic == CLOCKWORK_COPY_MAGIC);
    CHECK(header.bytes == first);
    REQUIRE(header.state_bytes > sizeof(ClockworkCopyState));
    // The state starts with the arena's header: a reader finds every region from it.
    ClockworkCopyState state {};
    std::memcpy(&state, bytes.data() + sizeof header, sizeof state);
    ClockworkArenaHeader arena {};
    std::memcpy(&arena, bytes.data() + sizeof header + sizeof state, sizeof arena);
    CHECK(arena.magic == CLOCKWORK_ARENA_MAGIC);
    CHECK(arena.arena_bytes == state.arena_bytes);
    CHECK(state.state_end <= state.arena_bytes);

    // Request windows only: the copy made after the next block must not contain the state.
    clockwork_client_copy_bytes(c, 0, nullptr, 0);
    render(e.h, 64, 64);
    const uint32_t next = clockwork_client_copy_bytes(c, 0, nullptr, 0);
    REQUIRE(next >= sizeof(ClockworkCopyHeader));
    bytes.assign(next, 0);
    REQUIRE(clockwork_client_copy(c, 0, nullptr, 0, bytes.data(), next) == next);
    std::memcpy(&header, bytes.data(), sizeof header);
    CHECK(header.magic == CLOCKWORK_COPY_MAGIC);
    CHECK(header.state_bytes == 0u);
}

// In the plugin, client threads run while the host renders: one sends, another waits, polls and reads the clock
// and the page copy. Every ping must be answered on the polling thread with its token.
TEST_CASE("sandbox: send, wait, poll, clock and copy from other threads while blocks render, and every ping is answered", "[sandbox]") {
    Handle e;
    REQUIRE(e.h != nullptr);
    ClockworkClient* c = clockwork_embed_client(e.h);
    const auto ping = osc_test::message("/dummy/ping");
    std::atomic<bool> stop { false };
    std::atomic<uint32_t> sent { 0 }, pongs { 0 }, clocks { 0 }, copies { 0 };
    const auto take = [&] {
        ClockworkClientMessage m[64];
        for (uint32_t n; (n = clockwork_client_poll(c, m, 64)) > 0;)
            for (uint32_t i = 0; i < n; ++i)
                if (m[i].token == 7 && osc_test::parseAddress(m[i].bytes, m[i].length) == "/dummy/pong") ++pongs;
    };
    std::thread sender([&] {
        while (!stop.load()) {
            if (clockwork_client_send(c, ping.ptr(), ping.size(), 7) == CLOCKWORK_OK) ++sent;
            std::this_thread::sleep_for(std::chrono::microseconds(150));
        }
    });
    std::thread reader([&] {
        uint32_t seen = 0;
        std::vector<uint8_t> copy(4u << 20);
        while (!stop.load()) {
            clockwork_client_wait(c, &seen, 20);
            take();
            ClockworkClientClock clock {};
            clock.struct_bytes = sizeof clock;
            if (clockwork_client_clock(c, &clock) == CLOCKWORK_OK && clock.bpm > 0.0) ++clocks;
            if (clockwork_client_copy(c, CLOCKWORK_COPY_METRICS, nullptr, 0, copy.data(), static_cast<uint32_t>(copy.size())) > 0) ++copies;
        }
    });
    for (int i = 0; i < 3000; ++i) render(e.h, 64, 64);
    stop.store(true);
    clockwork_client_wake(c);
    sender.join();
    reader.join();
    // Collect the replies that were still queued when the threads stopped.
    for (int i = 0; i < 8; ++i) render(e.h, 64, 64);
    take();
    CHECK(sent.load() > 0u);
    CHECK(pongs.load() == sent.load());
    CHECK(clocks.load() > 0u);
    CHECK(copies.load() > 0u);
}

// The control side (lanes_internal.h), which the embed layer uses for gamepad requests. The audio thread passes
// a request the engine cannot answer to side->offer(). The side writes it to the control ring, its thread
// replies, and the reply reaches the sender with its token. Requests the side does not accept are rejected.
// An event written with clockwork_ingress_write() from another thread reaches a client subscribed to that kind.
TEST_CASE("sandbox: a control side receives gamepad requests, its replies reach the sender, and ingress events reach a subscriber",
          "[sandbox]") {
    Handle e;
    REQUIRE(e.h != nullptr);
    ClockworkClient* c = clockwork_embed_client(e.h);
    ClockworkCore* core = clockwork_client_core(c);
    REQUIRE(core != nullptr);

    struct Side {
        ClockworkCore* core;
        std::atomic<uint32_t> offered { 0 };
    } state { core };
    const ClockworkControlSide side {
        [](void* ctx, const void* callCtx, const uint8_t* data, std::size_t len) -> bool {
            auto* s = static_cast<Side*>(ctx);
            if (len < 20 || std::memcmp(data, "/clockwork/gamepad/", 19) != 0) return false;
            ++s->offered;
            return clockwork_control_ring_write(s->core, data, static_cast<uint32_t>(len),
                                                static_cast<const DrainCallCtx*>(callCtx)->token);
        },
        &state
    };
    RingReader pass { "sandbox-test-control" };
    std::atomic<uint32_t> answered { 0 };
    clockwork::drainControlRing(pass, core, [&](const DrainCallCtx& cc, const uint8_t* d, uint32_t n) {
        ++answered;
        const auto reply = osc_test::message("/test/answered", osc_test::parseAddress(d, n).c_str());
        clockwork_egress_nrt_write(core, cc.token, reply.ptr(), reply.size());
    });
    clockwork_control_side(core, &side);

    // A gamepad request: offer() gets it during render, pass.pass() replies, and the client receives the reply.
    const auto mine = osc_test::message("/clockwork/gamepad/list");
    REQUIRE(clockwork_client_send(c, mine.ptr(), mine.size(), 0x77) == CLOCKWORK_OK);
    render(e.h, 128, 64);
    CHECK(state.offered.load() == 1u);
    pass.pass();
    CHECK(answered.load() == 1u);
    CHECK(takeReply(c, 0x77, "/test/answered"));

    // A request nobody handles: the client receives /clockwork/error.
    const auto nobodys = osc_test::message("/clockwork/nobody/there");
    REQUIRE(clockwork_client_send(c, nobodys.ptr(), nobodys.size(), 0x78) == CLOCKWORK_OK);
    render(e.h, 128, 64);
    CHECK(state.offered.load() == 1u);
    CHECK(takeReply(c, 0x78, "/clockwork/error"));

    // An event, after the client has subscribed to gamepad events.
    const auto subscribe = osc_test::message("/clockwork/gamepad/notify/subscribe");
    REQUIRE(clockwork_client_send(c, subscribe.ptr(), subscribe.size(), 0) == CLOCKWORK_OK);
    render(e.h, 128, 64);
    pass.pass();
    ClockworkClientMessage m[64];
    while (clockwork_client_poll(c, m, 64) > 0) {}
    const auto button = osc_test::message("/clockwork/gamepad/in/button", 0, 3, 1);
    std::thread poller([&] { CHECK(clockwork_ingress_write(core, button.ptr(), button.size(), 0)); });
    poller.join();
    render(e.h, 128, 64);
    CHECK(takeReply(c, 0, "/clockwork/gamepad/in/button"));

    clockwork_control_side(core, nullptr);
}

// clockwork_log() from a host thread queues its message outside the module, so the client receives it without a
// render and the logging thread never enters the module.
TEST_CASE("sandbox: clockwork_log from another thread reaches clockwork_client_poll without a render", "[sandbox]") {
    Handle e;
    REQUIRE(e.h != nullptr);
    ClockworkClient* c = clockwork_embed_client(e.h);
    ClockworkCore* core = clockwork_client_core(c);
    render(e.h, 128, 64);
    ClockworkClientMessage m[64];
    while (clockwork_client_poll(c, m, 64) > 0) {}

    std::thread other([core] { clockwork_log(core, "logged from another thread"); });
    other.join();
    bool heard = false;
    uint64_t logged = 0;
    for (uint32_t n; (n = clockwork_client_poll(c, m, 64)) > 0;)
        for (uint32_t k = 0; k < n; ++k) {
            const std::string text(reinterpret_cast<const char*>(m[k].bytes), m[k].length);
            if (text.find("logged from another thread") == std::string::npos) continue;
            heard = true;
            logged = m[k].ntp;
        }
    CHECK(heard);

    // A message the host queues itself carries the time of the latest block rendered. A pong written by the next
    // block is one block later (to a tenth of a block: a block's time is held in a double).
    CHECK(logged != 0u);
    const auto ping = osc_test::message("/dummy/ping");
    REQUIRE(clockwork_client_send(c, ping.ptr(), ping.size(), 0x77) == CLOCKWORK_OK);
    render(e.h, kBlock, kBlock);
    uint64_t pong = 0;
    for (uint32_t n; (n = clockwork_client_poll(c, m, 64)) > 0;)
        for (uint32_t k = 0; k < n; ++k)
            if (m[k].token == 0x77) pong = m[k].ntp;
    const uint64_t blockNtp = static_cast<uint64_t>(kBlock / kRate * 4294967296.0);
    CHECK(pong - logged > blockNtp - blockNtp / 10u);
    CHECK(pong - logged < blockNtp + blockNtp / 10u);
}

#ifndef _WIN32
// fd_write (sandbox_imports.c) passes a module's stdout and stderr text to the ClockworkSandboxLine callback. With
// no callback it must discard the text: writing it to the process's stderr would put it where a plugin's user never
// sees it, and into the host application's output. The second half redirects fd 2 to a pipe to check that.
TEST_CASE("sandbox imports: fd_write passes text to the line callback, and writes nothing to stderr without one", "[sandbox]") {
    std::vector<uint8_t> bytes(65536);
    wasm_rt_memory_t memory {};
    memory.data = bytes.data();
    memory.size = bytes.size();
    const char text[] = "assertion failed: x > 0\n";
    const uint32_t length = sizeof text - 1;
    std::memcpy(&bytes[256], text, length);
    const uint32_t iov[2] = { 256, length };   // one iovec at offset 64: pointer, length
    std::memcpy(&bytes[64], iov, sizeof iov);

    std::string received;
    w2c_wasi__snapshot__preview1 wasi {
        &memory,
        [](void* ctx, int fd, const char* chunk, size_t n) { if (fd == 2) static_cast<std::string*>(ctx)->append(chunk, n); },
        &received
    };
    CHECK(w2c_wasi__snapshot__preview1_fd_write(&wasi, 2, 64, 1, 128) == 0);
    CHECK(received == text);
    uint32_t written = 0;
    std::memcpy(&written, &bytes[128], 4);
    CHECK(written == length);
    CHECK(w2c_wasi__snapshot__preview1_fd_write(&wasi, 3, 64, 1, 128) == 8);   // EBADF: only fd 1 and 2 exist

    int fds[2];
    REQUIRE(pipe(fds) == 0);
    std::fflush(stderr);
    const int saved = dup(STDERR_FILENO);
    dup2(fds[1], STDERR_FILENO);
    wasi.line = nullptr;
    const uint32_t status = w2c_wasi__snapshot__preview1_fd_write(&wasi, 2, 64, 1, 128);
    std::fflush(stderr);
    dup2(saved, STDERR_FILENO);
    close(saved);
    close(fds[1]);
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    char leaked[64];
    const ssize_t leakedBytes = read(fds[0], leaked, sizeof leaked);
    close(fds[0]);
    CHECK(status == 0);
    CHECK(leakedBytes <= 0);
}
#endif

// A trap in the module must stop only that engine. clockwork_embed_test_trap() forces one in the next block. The
// render that hits it and every later render output silence, clockwork_embed_fault() returns the reason,
// clockwork_client_send() returns E_NO_INSTANCE, the client receives a /clockwork/debug message with the reason,
// and the handle still closes. An engine attached afterwards works.
TEST_CASE("sandbox: a trapped engine renders silence, reports the fault and rejects sends, and a new engine still works", "[sandbox]") {
    {
        Handle e;
        REQUIRE(e.h != nullptr);
        ClockworkClient* c = clockwork_embed_client(e.h);
        render(e.h, 128, 64);
        CHECK(clockwork_embed_fault(e.h) == nullptr);

        clockwork_embed_test_trap(e.h);
        const Output after = render(e.h, 256, 64);
        const char* why = clockwork_embed_fault(e.h);
        REQUIRE(why != nullptr);
        CHECK(std::string(why).size() > 0);
        CHECK(peak(after.l) == 0.0f);
        CHECK(peak(after.r) == 0.0f);

        const auto ping = osc_test::message("/dummy/ping");
        CHECK(clockwork_client_send(c, ping.ptr(), ping.size(), 5) == CLOCKWORK_E_NO_INSTANCE);

        bool logged = false;
        ClockworkClientMessage m[64];
        for (uint32_t n; (n = clockwork_client_poll(c, m, 64)) > 0;)
            for (uint32_t k = 0; k < n; ++k) {
                const std::string text(reinterpret_cast<const char*>(m[k].bytes), m[k].length);
                logged = logged || text.find("sandbox module trapped") != std::string::npos;
            }
        CHECK(logged);
        render(e.h, 128, 64);   // rendering a trapped engine again must not crash
    }
    Handle next;
    REQUIRE(next.h != nullptr);
    ClockworkClient* c = clockwork_embed_client(next.h);
    const auto ping = osc_test::message("/dummy/ping");
    REQUIRE(clockwork_client_send(c, ping.ptr(), ping.size(), 6) == CLOCKWORK_OK);
    render(next.h, 128, 64);
    CHECK(takeReply(c, 6, "/dummy/pong"));
}

// A plugin's editor can be closed and opened again, and the host may not be rendering then. The new page requests
// STATE until a copy has the state. Its first request gets the latest copy, which has none: the old page's last
// requests were for windows only. Its second gets the newest copy that has the state, because no block has ended
// since the first. When a block has ended, the latest copy has the state as it is then.
TEST_CASE("sandbox: a second request for STATE gets the newest copy with the state when no block has ended since the first", "[sandbox]") {
    Handle e;
    REQUIRE(e.h != nullptr);
    ClockworkClient* c = clockwork_embed_client(e.h);
    std::vector<uint8_t> bytes(4u << 20);
    ClockworkCopyHeader header {};
    const auto copy = [&](uint32_t parts) {
        const uint32_t n = clockwork_client_copy(c, parts, nullptr, 0, bytes.data(), static_cast<uint32_t>(bytes.size()));
        header = ClockworkCopyHeader {};
        if (n >= sizeof header) std::memcpy(&header, bytes.data(), sizeof header);
        return n;
    };

    // The first page: STATE, a block, then windows only on every frame.
    REQUIRE(copy(CLOCKWORK_COPY_STATE) > 0u);
    REQUIRE(header.state_bytes > 0u);           // the copy clockwork_init() made
    const uint32_t atInit = header.serial;
    render(e.h, 64, 64);
    REQUIRE(copy(0) > 0u);
    REQUIRE(header.state_bytes > 0u);           // the copy made after that block, for the first request
    const uint32_t newest = header.serial;
    REQUIRE(newest != atInit);
    for (int frame = 0; frame < 4; ++frame) {
        render(e.h, 64, 64);
        REQUIRE(copy(0) > 0u);
    }
    REQUIRE(header.state_bytes == 0u);          // the latest copy has no state

    // The second page, while the host does not render.
    REQUIRE(copy(CLOCKWORK_COPY_STATE) > 0u);
    CHECK(header.state_bytes == 0u);            // the latest copy
    const uint32_t size = clockwork_client_copy_bytes(c, CLOCKWORK_COPY_STATE, nullptr, 0);
    REQUIRE(copy(CLOCKWORK_COPY_STATE) == size);
    CHECK(header.state_bytes > 0u);
    CHECK(header.serial == newest);             // the newest with the state, not the one clockwork_init() made
    REQUIRE(copy(CLOCKWORK_COPY_STATE) == size);
    CHECK(header.serial == newest);             // and the same copy again while no block ends

    // The host renders again: the latest copy is the one made for those requests.
    render(e.h, 64, 64);
    REQUIRE(copy(0) > 0u);
    CHECK(header.state_bytes > 0u);
    CHECK(header.serial != newest);
}

// The module's replies are moved to the host's queue on the audio thread, some blocks before the host's thread
// polls them. Each keeps the engine's time when it was written (clockwork_client.h, ClockworkClientMessage::ntp).
TEST_CASE("sandbox: a reply the host polls carries the time of the block that wrote it", "[sandbox]") {
    Handle e;
    REQUIRE(e.h != nullptr);
    ClockworkClient* c = clockwork_embed_client(e.h);
    ClockworkClientMessage m[64];
    render(e.h, 256, 64);
    while (clockwork_client_poll(c, m, 64) > 0) {}   // the boot's replies
    // The time of the pong that answers a ping with `token`, polled after `later` more blocks have been rendered.
    const auto pongTime = [&](uint32_t token, uint32_t later) {
        const auto ping = osc_test::message("/dummy/ping");
        REQUIRE(clockwork_client_send(c, ping.ptr(), ping.size(), token) == CLOCKWORK_OK);
        render(e.h, kBlock * (1 + later), kBlock);
        uint64_t ntp = 0;
        int found = 0;
        for (uint32_t n; (n = clockwork_client_poll(c, m, 64)) > 0;)
            for (uint32_t i = 0; i < n; ++i)
                if (m[i].token == token && osc_test::parseAddress(m[i].bytes, m[i].length) == "/dummy/pong") {
                    ntp = m[i].ntp;
                    ++found;
                }
        REQUIRE(found == 1);
        return ntp;
    };
    const uint64_t first = pongTime(0x11, 0);
    CHECK(first != 0u);
    // The second ping is sent one block after the first was answered, and its pong is polled three blocks late:
    // its time is one block after the first pong's, not four. The engine keeps a block's time as seconds in a
    // double, which holds about half a microsecond at today's date, so two blocks are a block apart to within
    // that. A tenth of a block either way tells one block from four.
    const uint64_t second = pongTime(0x22, 3);
    const uint64_t blockNtp = static_cast<uint64_t>(kBlock / kRate * 4294967296.0);
    CHECK(second - first > blockNtp - blockNtp / 10u);
    CHECK(second - first < blockNtp + blockNtp / 10u);
}

// The host of a sandboxed engine sends with clockwork_client_send(), which queues the message. clockwork_tick() passes
// it to the module's clockwork_client_send(), which writes it to the engine's ring and counts it in the engine's
// metrics (osc_out_messages_sent, osc_out_bytes_sent). A reader has those in a copy's state. The plugin's page shows
// them as the messages sent to the engine.
TEST_CASE("sandbox: a message the host sends is counted in the engine's metrics", "[sandbox]") {
    Handle e;
    REQUIRE(e.h != nullptr);
    ClockworkClient* c = clockwork_embed_client(e.h);
    std::vector<uint8_t> bytes(4u << 20);
    // The two counters, from the state in the copy made after a block: request it, render, take it.
    const auto sent = [&]() -> std::pair<uint32_t, uint32_t> {
        clockwork_client_copy(c, CLOCKWORK_COPY_STATE, nullptr, 0, bytes.data(), static_cast<uint32_t>(bytes.size()));
        render(e.h, 64, 64);
        const uint32_t n = clockwork_client_copy(c, 0, nullptr, 0, bytes.data(), static_cast<uint32_t>(bytes.size()));
        ClockworkCopyHeader header {};
        REQUIRE(n >= sizeof header + sizeof(ClockworkCopyState) + sizeof(ClockworkArenaHeader));
        std::memcpy(&header, bytes.data(), sizeof header);
        REQUIRE(header.state_bytes > 0u);
        // The arena's bytes from its start follow the state's four words: its header, then the region.
        const uint8_t* arena = bytes.data() + sizeof header + sizeof(ClockworkCopyState);
        ClockworkArenaHeader table {};
        std::memcpy(&table, arena, sizeof table);
        const ClockworkArenaEntry* metrics = clockwork_arena_find(&table, CLOCKWORK_ARENA_CLOCKWORK_METRICS);
        REQUIRE(metrics != nullptr);
        uint32_t words[11] = {};
        std::memcpy(words, arena + metrics->offset, sizeof words);
        return { words[9], words[10] };   // oscOutMessagesSent, oscOutBytesSent (metrics_schema.h)
    };

    const auto before = sent();
    const auto ping = osc_test::message("/dummy/ping");
    for (uint32_t token = 1; token <= 3; ++token)
        REQUIRE(clockwork_client_send(c, ping.ptr(), ping.size(), token) == CLOCKWORK_OK);
    render(e.h, 64, 64);
    const auto after = sent();
    CHECK(after.first - before.first == 3u);
    CHECK(after.second - before.second == 3u * ping.size());
}

extern "C" int clockwork_test_reserve(uint64_t initial_pages, uint64_t max_pages);

// wasm2c's wasm_rt_allocate_memory() calls abort() when it cannot reserve a module's memory, which in a plugin would
// end the host's process. sandbox_wasm_rt_mem.c compiles it with a trap in place of abort(), so
// clockwork_sandbox_module_new() returns NULL and clockwork_core_new() reports CLOCKWORK_E_NOMEM.
// clockwork_test_reserve() (sandbox_reserve_probe.c) calls wasm_rt_allocate_memory() directly: first for a memory of
// at most 16 pages, which is allocated, then for one of at most 2^40 pages (2^56 bytes), which no process can reserve.
TEST_CASE("sandbox: wasm_rt_allocate_memory() traps instead of calling abort() when it cannot reserve the memory", "[sandbox]") {
    CHECK(clockwork_test_reserve(1, 16) == 0);
    CHECK(clockwork_test_reserve(1, uint64_t(1) << 40) == 1);
}

extern "C" int clockwork_test_add_carry(unsigned char carry_in, uint64_t a, uint64_t b, uint64_t sum, unsigned char carry);

// wasm2c's generated C checks every memory access with _addcarry_u64() when the compiler is MSVC. MSVC has that
// intrinsic only for x86-64, so on other processors sandbox_compat.h makes the call go to clockwork_add_carry_u64().
// These are the cases at the edges of a 64-bit sum: each must give the sum and carry that _addcarry_u64() gives.
TEST_CASE("sandbox: clockwork_add_carry_u64() returns the sum and carry of _addcarry_u64()", "[sandbox]") {
    const uint64_t max = UINT64_MAX;
    CHECK(clockwork_test_add_carry(0, 1, 2, 3, 0) == 1);
    CHECK(clockwork_test_add_carry(0, max, 1, 0, 1) == 1);
    CHECK(clockwork_test_add_carry(1, max, 0, 0, 1) == 1);
    CHECK(clockwork_test_add_carry(1, max - 1, 0, max, 0) == 1);
    CHECK(clockwork_test_add_carry(1, max, max, max, 1) == 1);
}
