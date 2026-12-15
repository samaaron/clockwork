// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_embed_gamepad.cpp — game controllers on an engine its host ticks
 * (clockwork_embed_attach with CLOCKWORK_EMBED_GAMEPAD).
 *
 * A booted engine answers /clockwork/gamepad/ on its control pass
 * (test_gamepad.cpp, test_host_control.cpp). An attached one has the same
 * control side when it asks for it: the audio thread hands it the gamepad
 * verbs it cannot answer itself, on the control ring every engine has, and
 * the same GamepadControl answers them off the audio thread, on a thread of
 * the engine's or on the host's
 * (CLOCKWORK_EMBED_HOST_CONTROL and clockwork_embed_control_pass, which is how
 * these cases run it: one pass exactly when the case says).
 *
 * What stays where it was is pinned here too: the clock is answered inside the
 * render with no pass, a verb that is nobody's is refused there, and an engine
 * that did not ask for controllers refuses their verbs as it always did.
 *
 * No controller hardware is needed: the device list is whatever the machine
 * has, usually none, and no case depends on which.
 */
#include <catch2/catch_test_macros.hpp>
#include "GamepadCases.h"
#include "LanesFixture.h"
#include "OscTestUtils.h"
#include "clockwork_embed.h"
#include "clockwork_config.h"   // clockwork_log
#include "lanes/lanes.h"
#include "lanes/lanes_internal.h"   // clockwork_control_ring_write
// Two cases read a native core's rings directly (core_state.h). A sandboxed core (src/sandbox) keeps its rings
// inside module memory, so those two cases are compiled out for CLOCKWORK_SANDBOX and test_sandbox_embed.cpp
// covers the same behaviour. All other cases run against both kinds of core.
#if !CLOCKWORK_SANDBOX
#include "core_state.h"
#include "shared_memory.h"   // RingCursors
#endif

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifdef CLOCKWORK_GAMEPAD

namespace {

constexpr uint32_t kHostRuns = CLOCKWORK_EMBED_GAMEPAD | CLOCKWORK_EMBED_HOST_CONTROL;

struct Heard {
    uint32_t token;
    osc_test::ParsedReply said;
};

// An attached engine, with the flags a case asks for.
struct Engine {
    ClockworkEmbed* h = nullptr;
    explicit Engine(uint32_t flags) {
        ClockworkEmbedConfig c {};
        c.struct_bytes      = sizeof c;
        c.sample_rate       = lanes_test::kSampleRate;
        c.block_size        = lanes_test::kBufLength;
        c.input_channels    = lanes_test::kInChannels;
        c.output_channels   = lanes_test::kOutChannels;
        c.max_render_frames = 1024;
        c.flags             = flags;
        ClockworkStatus st  = CLOCKWORK_OK;
        h = clockwork_embed_attach(&c, &st);
        REQUIRE(h != nullptr);
    }
    ~Engine() { clockwork_embed_close(h); }
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    ClockworkClient* client() const { return clockwork_embed_client(h); }
    ClockworkCore* core() const { return clockwork_client_core(client()); }

    void send(const osc_test::Packet& p, uint32_t token = 1) const {
        REQUIRE(clockwork_client_send(client(), p.ptr(), p.size(), token) == CLOCKWORK_OK);
    }
    // A buffer rendered: the audio thread takes what was sent.
    void render(uint32_t frames = 512) const {
        std::vector<float> l(frames), r(frames);
        float* out[2] = { l.data(), r.data() };
        REQUIRE(clockwork_embed_render(h, out, 2, nullptr, 0, frames) == frames);
    }
    // Everything the client was sent since it was last asked.
    std::vector<Heard> heard() const {
        std::vector<Heard> all;
        ClockworkClientMessage m[64];
        for (uint32_t n; (n = clockwork_client_poll(client(), m, 64)) > 0;)
            for (uint32_t k = 0; k < n; ++k) all.push_back({ m[k].token, osc_test::parseReply(m[k].bytes, m[k].length) });
        return all;
    }
    // One round, as a host makes them: a buffer, a control pass, and a second
    // buffer for what the pass sent into the engine to be told (a devices
    // change is an event, and events are routed on the audio thread).
    std::vector<Heard> round() const {
        render();
        clockwork_embed_control_pass(h);
        render();
        return heard();
    }
};

const Heard* find(const std::vector<Heard>& all, const std::string& address) {
    for (const auto& one : all)
        if (one.said.address == address) return &one;
    return nullptr;
}
int count(const std::vector<Heard>& all, const std::string& address) {
    int n = 0;
    for (const auto& one : all) n += one.said.address == address;
    return n;
}
std::string addresses(const std::vector<Heard>& all) {
    std::string s;
    for (const auto& one : all) s += one.said.address + " ";
    return s;
}

} // namespace

TEST_CASE("embed gamepad: an attached engine that asked for controllers lists them, once its control side has passed",
          "[embed][gamepad]") {
    Engine e(kHostRuns);
    e.render();
    e.heard();

    e.send(osc_test::message("/clockwork/gamepad/devices/list"), 7);
    // The audio thread cannot answer it and does not refuse it: it is the control side's, and waits for it.
    e.render();
    auto before = e.heard();
    INFO("heard before the pass: " << addresses(before));
    CHECK(find(before, "/clockwork/gamepad/devices.reply") == nullptr);
    CHECK(find(before, "/clockwork/error") == nullptr);

    CHECK(clockwork_embed_control_pass(e.h) == 1);
    auto after = e.heard();
    INFO("heard after the pass: " << addresses(after));
    const Heard* reply = find(after, "/clockwork/gamepad/devices.reply");
    REQUIRE(reply != nullptr);
    CHECK(reply->token == 7u);                 // to the caller that asked
    CHECK(reply->said.argInt(0) >= 0);         // the count: none is an answer too
}

TEST_CASE("embed gamepad: subscribing answers with the devices there are, then the acknowledgement, every time it is asked",
          "[embed][gamepad]") {
    Engine e(kHostRuns);
    e.render();
    e.heard();

    for (int32_t ask : { 52, 53 }) {
        e.send(osc_test::message("/clockwork/gamepad/notify/subscribe", ask), 9);
        const auto all = e.round();
        INFO("asked with " << ask << ", heard: " << addresses(all));
        int devices = -1, ack = -1;
        for (int k = 0; k < static_cast<int>(all.size()); ++k) {
            if (all[k].said.address == "/clockwork/gamepad/devices.reply" && devices < 0) devices = k;
            if (all[k].said.address == "/clockwork/gamepad/notify/subscribe.reply") {
                ack = k;
                CHECK(all[k].said.argInt(0) == ask);
                CHECK(all[k].token == 9u);
            }
        }
        // A client that asks again (its acknowledgement was lost, it reconnected) is told the devices again.
        CHECK(devices >= 0);
        CHECK(ack > devices);
        CHECK(find(all, "/clockwork/error") == nullptr);
    }
    CHECK((clockwork_client_wanted(e.core()) & CLOCKWORK_WANTS_GAMEPAD) != 0u);
}

TEST_CASE("embed gamepad: a refresh, and a mute that changes something, tell the client its devices",
          "[embed][gamepad]") {
    Engine e(kHostRuns);
    e.send(osc_test::message("/clockwork/gamepad/notify/subscribe"));
    e.round();

    e.send(osc_test::message("/clockwork/gamepad/refresh"));
    auto all = e.round();
    INFO("after refresh: " << addresses(all));
    CHECK(count(all, "/clockwork/gamepad/devices") == 1);

    osc_test::Builder mute;
    mute.begin("/clockwork/gamepad/enable") << "*" << static_cast<osc::int32>(0);
    const osc_test::Packet muted = mute.end();
    e.send(muted);
    all = e.round();
    INFO("after muting every controller: " << addresses(all));
    CHECK(count(all, "/clockwork/gamepad/devices") == 1);
    // muted already: nothing changed, nothing to tell
    e.send(muted);
    CHECK(count(e.round(), "/clockwork/gamepad/devices") == 0);

    // rumble with no controller to rumble: taken, and nothing breaks
    osc_test::Builder rumble;
    rumble.begin("/clockwork/gamepad/out/rumble") << "*" << 1.0f << 0.5f << static_cast<osc::int32>(100);
    e.send(rumble.end());
    e.send(osc_test::message("/clockwork/gamepad/out/rumble_stop", "*"));
    all = e.round();
    CHECK(find(all, "/clockwork/error") == nullptr);
}

TEST_CASE("embed gamepad: a verb with the wrong arguments is refused as malformed, and one that is no verb as unknown",
          "[embed][gamepad]") {
    Engine e(kHostRuns);
    e.render();
    e.heard();

    e.send(osc_test::message("/clockwork/gamepad/enable"), 3);     // no controller named, no flag
    e.send(osc_test::message("/clockwork/gamepad/bogus"), 4);
    const auto all = e.round();
    INFO("heard: " << addresses(all));
    bool malformed = false, unknown = false;
    for (const auto& one : all) {
        if (one.said.address != "/clockwork/error") continue;
        if (one.said.argString(0) == "/clockwork/gamepad/enable") { malformed = one.said.argString(1) == "malformed" && one.token == 3u; }
        if (one.said.argString(0) == "/clockwork/gamepad/bogus") { unknown = one.said.argString(1) == "unknown clockwork verb" && one.token == 4u; }
    }
    CHECK(malformed);
    CHECK(unknown);
}

TEST_CASE("embed gamepad: a verb on the control ring whose address does not end inside it is dropped unanswered, and the next is answered",
          "[embed][gamepad][control-ring]") {
    // Only something that writes the ring itself can put one there: a sandboxed engine whose memory is corrupted,
    // or a booted engine's peer. Every handler reads the address as a C string, which would run past the verb.
    Engine e(kHostRuns);
    e.render();
    e.heard();

    const std::string bare = "/clockwork/gamepad/devices/list";   // no NUL
    REQUIRE(clockwork_control_ring_write(e.core(), reinterpret_cast<const uint8_t*>(bare.data()),
                                         static_cast<uint32_t>(bare.size()), 8));
    const auto list = osc_test::message("/clockwork/gamepad/devices/list");
    REQUIRE(clockwork_control_ring_write(e.core(), list.ptr(), list.size(), 9));
    clockwork_embed_control_pass(e.h);
    const auto all = e.heard();
    INFO("heard: " << addresses(all));
    for (const auto& one : all) CHECK(one.token != 8u);
    const Heard* reply = find(all, "/clockwork/gamepad/devices.reply");
    REQUIRE(reply != nullptr);
    CHECK(reply->token == 9u);
}

TEST_CASE("embed gamepad: the control side takes only what is its own; the clock is answered in the render, and nobody's verb refused there",
          "[embed][gamepad]") {
    Engine e(kHostRuns);
    e.render();
    e.heard();

    e.send(osc_test::message("/clockwork/clock/tempo/get", 5));
    e.send(osc_test::message("/clockwork/nobodys/verb"), 6);
    e.render();                                  // no control pass
    const auto all = e.heard();
    INFO("heard: " << addresses(all));
    CHECK(find(all, "/clockwork/clock/tempo.reply") != nullptr);
    const Heard* refused = find(all, "/clockwork/error");
    REQUIRE(refused != nullptr);
    CHECK(refused->said.argString(0) == "/clockwork/nobodys/verb");
    CHECK(refused->said.argString(1) == "unknown clockwork verb");
    // and the pass has nothing of theirs to do
    clockwork_embed_control_pass(e.h);
    CHECK(e.heard().empty());
}

#if !CLOCKWORK_SANDBOX
TEST_CASE("embed gamepad: the audio thread hands a controller's verb to the control pass on the engine's own control ring",
          "[embed][gamepad][control-ring]") {
    // The ring every engine has for its control verbs (lanes.h, docs/RESTARTS.md): a booted engine's client writes
    // it, and here the audio thread does. No ring is made for an attached engine that a booted one does not have.
    Engine e(kHostRuns);
    e.render();
    e.heard();
    const auto* control = reinterpret_cast<const ControlRingCursors*>(
        clockwork::arena_base(e.core()) + clockwork::layout_of(e.core()).control_ring_start);
    const int32_t written = control->sequence.load();   // only a write moves it

    // The engine does not SERVE the ring: its client's verbs all ride the in ring, in order with one another, which
    // is what keeps the clock's on the audio thread.
    CHECK(clockwork_control_served(e.core()) == 0);
    e.send(osc_test::message("/clockwork/gamepad/devices/list"), 7);
    CHECK(control->sequence.load() == written);          // not by the client
    e.render();
    CHECK(control->sequence.load() != written);          // by the audio thread
    CHECK(control->head.load() != control->tail.load()); // and it waits there for the pass

    // The clock's verb is answered in the render and never touches it.
    const int32_t after = control->sequence.load();
    e.send(osc_test::message("/clockwork/clock/tempo/get", 5));
    e.render();
    CHECK(control->sequence.load() == after);

    clockwork_embed_control_pass(e.h);
    CHECK(control->head.load() == control->tail.load());
    const auto all = e.heard();
    INFO("heard: " << addresses(all));
    const Heard* reply = find(all, "/clockwork/gamepad/devices.reply");
    REQUIRE(reply != nullptr);
    CHECK(reply->token == 7u);
}
#endif

TEST_CASE("embed gamepad: an engine that did not ask for controllers refuses their verbs in the render, as it always has",
          "[embed][gamepad]") {
    Engine e(0);
    e.render();
    e.heard();

    e.send(osc_test::message("/clockwork/gamepad/devices/list"), 7);
    e.render();
    const auto all = e.heard();
    INFO("heard: " << addresses(all));
    const Heard* refused = find(all, "/clockwork/error");
    REQUIRE(refused != nullptr);
    CHECK(refused->said.argString(0) == "/clockwork/gamepad/devices/list");
    CHECK(refused->said.argString(1) == "unknown clockwork verb");
    // there is no control side to pass
    CHECK(clockwork_embed_control_pass(e.h) == 0);
}

TEST_CASE("embed gamepad: devices/list still gets a reply after clockwork_embed_reconfigure to another sample rate",
          "[embed][gamepad]") {
    // A plugin host calls clockwork_embed_reconfigure() when it changes sample rate. A new rate runs
    // clockwork_init() again, and the control side set at attach must still receive gamepad requests.
    Engine e(kHostRuns);
    e.render();
    e.heard();

    ClockworkEmbedConfig c {};
    c.struct_bytes      = sizeof c;
    c.sample_rate       = lanes_test::kSampleRate * 2;
    c.block_size        = lanes_test::kBufLength;
    c.input_channels    = lanes_test::kInChannels;
    c.output_channels   = lanes_test::kOutChannels;
    c.max_render_frames = 1024;
    c.flags             = kHostRuns;
    REQUIRE(clockwork_embed_reconfigure(e.h, &c) == CLOCKWORK_OK);

    e.send(osc_test::message("/clockwork/gamepad/devices/list"), 9);
    const auto all = e.round();
    INFO("heard: " << addresses(all));
    const Heard* reply = find(all, "/clockwork/gamepad/devices.reply");
    REQUIRE(reply != nullptr);
    CHECK(reply->token == 9u);
}

TEST_CASE("embed gamepad: with a control thread of its own the engine answers without the host passing",
          "[embed][gamepad]") {
    Engine e(CLOCKWORK_EMBED_GAMEPAD);
    e.render();
    e.heard();
    // the pass is the engine's thread's: the host is refused it
    CHECK(clockwork_embed_control_pass(e.h) == 0);

    e.send(osc_test::message("/clockwork/gamepad/devices/list"), 7);
    // The host only renders and polls. The answer comes when the engine's thread has run, which is when it is
    // woken, not when a clock says: so this waits on the answer, with an end far beyond any it should need.
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    bool answered = false;
    while (!answered && std::chrono::steady_clock::now() < give_up) {
        e.render(64);
        for (const auto& one : e.heard()) answered = answered || (one.said.address == "/clockwork/gamepad/devices.reply" && one.token == 7u);
        if (!answered) std::this_thread::yield();
    }
    CHECK(answered);
}

TEST_CASE("embed gamepad: two engines each answer their own client, and closing one leaves the other answering",
          "[embed][gamepad]") {
    Engine a(kHostRuns);
    auto b = std::make_unique<Engine>(kHostRuns);
    a.send(osc_test::message("/clockwork/gamepad/devices/list"), 11);
    b->send(osc_test::message("/clockwork/gamepad/devices/list"), 12);
    const auto from_a = a.round(), from_b = b->round();
    const Heard* ra = find(from_a, "/clockwork/gamepad/devices.reply");
    const Heard* rb = find(from_b, "/clockwork/gamepad/devices.reply");
    REQUIRE(ra != nullptr);
    REQUIRE(rb != nullptr);
    CHECK(ra->token == 11u);
    CHECK(rb->token == 12u);
    CHECK(count(from_a, "/clockwork/gamepad/devices.reply") == 1);

    // one engine muting every controller is its own affair: the other's are as they were
    osc_test::Builder mute;
    mute.begin("/clockwork/gamepad/enable") << "*" << static_cast<osc::int32>(0);
    a.send(osc_test::message("/clockwork/gamepad/notify/subscribe"));
    b->send(osc_test::message("/clockwork/gamepad/notify/subscribe"));
    a.round();
    b->round();
    a.send(mute.end());
    CHECK(count(a.round(), "/clockwork/gamepad/devices") == 1);
    CHECK(count(b->round(), "/clockwork/gamepad/devices") == 0);

    // a request on its way when its engine closes goes with it, cleanly
    b->send(osc_test::message("/clockwork/gamepad/devices/list"), 13);
    b->render();
    b.reset();
    a.send(osc_test::message("/clockwork/gamepad/devices/list"), 14);
    const auto after = a.round();
    const Heard* still = find(after, "/clockwork/gamepad/devices.reply");
    REQUIRE(still != nullptr);
    CHECK(still->token == 14u);
}

// ── A pad, end to end ───────────────────────────────────────────────────────
// The cases every kind of engine is held to (GamepadCases.h), on an attached
// one whose host runs the pass: a round is a render, a pass and a render, so
// what the client hears and when is exact.

namespace {

struct AttachedClient : gamepad_cases::Client {
    const Engine& engine;
    explicit AttachedClient(const Engine& e) : engine(e) {}
    void send(const osc_test::Packet& packet) override { engine.send(packet); }
    gamepad_cases::Heard heardUntil(const std::function<bool(const gamepad_cases::Heard&)>& enough) override {
        gamepad_cases::Heard all;
        // One round is all anything here needs; a few are allowed, and a
        // case that is never satisfied gets them all and says what it missed.
        for (int rounds = 0; rounds < 6 && !enough(all); ++rounds)
            for (auto& one : engine.round()) all.push_back(std::move(one.said));
        return all;
    }
};

} // namespace

TEST_CASE("embed gamepad: a client is told a pad arriving, each thing it does with its moment, and its leaving",
          "[embed][gamepad][scripted]") {
    Engine e(kHostRuns);
    AttachedClient client(e);
    gamepad_cases::aPadIsToldAsItArrivesPlaysAndLeaves(client, "scripted_attached_plays");
}

TEST_CASE("embed gamepad: a pad its client muted is not heard until it is unmuted",
          "[embed][gamepad][scripted]") {
    Engine e(kHostRuns);
    AttachedClient client(e);
    gamepad_cases::aMutedPadIsNotHeardUntilItIsUnmuted(client, "scripted_attached_muted", "scripted_attached_heard");
}

TEST_CASE("embed gamepad: a client that has not asked is told nothing of a pad",
          "[embed][gamepad][scripted]") {
    Engine e(kHostRuns);
    AttachedClient client(e);
    gamepad_cases::aClientThatHasNotAskedIsToldNothing(client, "scripted_attached_unasked");
}

TEST_CASE("embed gamepad: a pad one engine muted is still heard by the other",
          "[embed][gamepad][scripted]") {
    using namespace gamepad_cases;
    Engine a(kHostRuns), b(kHostRuns);
    AttachedClient muting(a), other(b);
    subscribe(muting);
    subscribe(other);
    Pad pad("scripted_attached_two_engines");
    untilRow(muting, pad.handle, 1);
    untilRow(other, pad.handle, 1);

    osc_test::Builder mute;
    mute.begin("/clockwork/gamepad/enable") << pad.handle.c_str() << static_cast<osc::int32>(0);
    muting.send(mute.end());
    const gamepad_cases::Heard told = untilRow(muting, pad.handle, 0);
    REQUIRE(devicesIn(told) != nullptr);
    // the mute is one engine's: the other is told of no change
    CHECK(devicesIn(other.heardUntil([](const gamepad_cases::Heard&) { return false; })) == nullptr);

    pad.button(kSouth, true, kMoment + 1);
    CHECK(buttonsOf(untilButtons(other, pad.handle, 1), pad.handle).size() == 1);
    CHECK(buttonsOf(muting.heardUntil([](const gamepad_cases::Heard&) { return false; }), pad.handle).empty());
}

#endif // CLOCKWORK_GAMEPAD

// A line logged from a thread that is not the one ticking must not be written to the ring only the ticking thread
// may write (RT-out, lock-free with one writer). An attached engine's client drains both rings, so such a line goes
// to the other, locked one, as it does on a booted engine (test_ring_concurrency.cpp says the rule).
#if !CLOCKWORK_SANDBOX
TEST_CASE("embed: a line logged off the ticking thread goes to the locked ring, never the ticking thread's own",
          "[embed][log]") {
    ClockworkEmbedConfig c {};
    c.struct_bytes      = sizeof c;
    c.sample_rate       = lanes_test::kSampleRate;
    c.block_size        = lanes_test::kBufLength;
    c.input_channels    = lanes_test::kInChannels;
    c.output_channels   = lanes_test::kOutChannels;
    c.max_render_frames = 1024;
    ClockworkStatus st = CLOCKWORK_OK;
    ClockworkEmbed* h = clockwork_embed_attach(&c, &st);
    REQUIRE(h != nullptr);
    ClockworkCore* core = clockwork_client_core(clockwork_embed_client(h));
    clockwork::CoreState* state = clockwork::state(core);
    RingCursors* cursors = clockwork::cursors_in(state->arena.at(), state->arena.layout);

    const int32_t ticking = cursors->out_head.load(), locked = cursors->nrt_out_head.load();
    std::thread other([core] { clockwork_log(core, "a line from a thread that is not ticking"); });
    other.join();
    CHECK(cursors->out_head.load() == ticking);
    CHECK(cursors->nrt_out_head.load() != locked);

    clockwork_embed_close(h);
}
#endif
