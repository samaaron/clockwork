// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_embed_midi.cpp — a host that supplies the MIDI itself (a DAW handing
 * a plugin its events), through clockwork_embed.h.
 *
 * In: bytes with a frame reach the client as the event any port's bytes
 * become, at the time of that frame. Out: a client's send to the host's port
 * comes back to the host in the render that holds its time, at its frame.
 * Both whatever the host's buffers and the engine's block.
 *
 * Every engine here keeps time from its frame count (time_origin_ntp), so a
 * frame's time is exact and nothing waits on a clock.
 */
#include <catch2/catch_test_macros.hpp>
#include "LanesFixture.h"
#include "OscTestUtils.h"
#include "clockwork_embed.h"
#include "clock/timetag.h"
#include "lanes/lanes.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace {
constexpr double kOrigin = 1000.0;

struct Host {
    ClockworkEmbed* h = nullptr;
    double rate = 0.0;
    uint64_t frames = 0;   // rendered so far
    explicit Host(const char* in = "daw", const char* out = "daw") {
        ClockworkEmbedConfig c {};
        c.struct_bytes      = sizeof c;
        c.sample_rate       = lanes_test::kSampleRate;
        c.block_size        = lanes_test::kBufLength;
        c.input_channels    = lanes_test::kInChannels;
        c.output_channels   = lanes_test::kOutChannels;
        c.max_render_frames = 2048;
        c.time_origin_ntp   = kOrigin;
        ClockworkStatus st = CLOCKWORK_OK;
        h = clockwork_embed_attach(&c, &st);
        REQUIRE(h != nullptr);
        rate = clockwork_embed_sample_rate(h);
        if (in || out) REQUIRE(clockwork_embed_midi_ports(h, in, out) == CLOCKWORK_OK);
    }
    ~Host() { clockwork_embed_close(h); }
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    void send(const osc_test::Packet& p) {
        REQUIRE(clockwork_client_send(clockwork_embed_client(h), p.ptr(), p.size(), 1) == CLOCKWORK_OK);
    }
    // A send for the time of `frame` in this host's count, as a client asks
    // the engine to hold one of its own verbs: "/clockwork/schedule <time>
    // <the message>". (A bundle is the guest's to hold, where the guest keeps
    // a schedule of its own.)
    void sendAt(uint64_t frame, const osc_test::Packet& p) {
        const double ntp = kOrigin + static_cast<double>(frame) / rate;
        osc_test::Builder b;
        b.begin("/clockwork/schedule")
            << osc::TimeTag(clockwork::Timetag::fromNtpSeconds(ntp).ntp())
            << osc::Blob(p.ptr(), static_cast<osc::osc_bundle_element_size_t>(p.size()));
        send(b.end());
    }
    // Everything the client was sent since it was last asked.
    std::vector<osc_test::ParsedReply> heard() {
        std::vector<osc_test::ParsedReply> all;
        ClockworkClientMessage m[64];
        for (uint32_t n; (n = clockwork_client_poll(clockwork_embed_client(h), m, 64)) > 0;)
            for (uint32_t k = 0; k < n; ++k) all.push_back(osc_test::parseReply(m[k].bytes, m[k].length));
        return all;
    }
    // What the host's port was sent in a render of `n` frames, each with its
    // frame in this host's count.
    struct Sent { uint64_t frame; std::vector<uint8_t> bytes; };
    std::vector<Sent> render(uint32_t n) {
        std::vector<float> l(n), r(n);
        float* out[2] = { l.data(), r.data() };
        REQUIRE(clockwork_embed_render(h, out, 2, nullptr, 0, n) == n);
        std::vector<Sent> sent;
        ClockworkEmbedMidi events[8];
        for (uint32_t got; (got = clockwork_embed_midi_out(h, events, 8)) > 0;)
            for (uint32_t i = 0; i < got; ++i) {
                REQUIRE(events[i].frame < n);
                REQUIRE(events[i].length <= 3);
                sent.push_back({ frames + events[i].frame,
                                 std::vector<uint8_t>(events[i].bytes, events[i].bytes + events[i].length) });
            }
        frames += n;
        return sent;
    }
    std::vector<Sent> renderAll(std::initializer_list<uint32_t> sizes) {
        std::vector<Sent> all;
        for (uint32_t n : sizes)
            for (auto& s : render(n)) all.push_back(std::move(s));
        return all;
    }
    ClockworkEmbedMidiStats stats() {
        ClockworkEmbedMidiStats s {};
        s.struct_bytes = sizeof s;
        REQUIRE(clockwork_embed_midi_stats(h, &s) == CLOCKWORK_OK);
        return s;
    }
    void wantMidi() {
        send(osc_test::message("/clockwork/midi/notify/subscribe"));
        render(256);
        heard();
    }
};

osc_test::Packet midiOut(const char* kind, const char* port, std::initializer_list<int32_t> values) {
    osc_test::Builder b;
    auto& s = b.begin((std::string("/clockwork/midi/out/") + kind).c_str());
    s << port;
    for (int32_t v : values) s << v;
    return b.end();
}

// The trailing timetag of an event, as NTP seconds.
double arrivalTime(const osc_test::ParsedReply& r) {
    REQUIRE(r.raw.size() >= 8);
    uint64_t t = 0;
    for (size_t i = r.raw.size() - 8; i < r.raw.size(); ++i) t = (t << 8) | r.raw[i];
    return clockwork::Timetag::fromNtp(t).ntpSeconds();
}

const uint8_t kNoteOn[3]  = { 0x90, 60, 100 };
const uint8_t kNoteOff[3] = { 0x80, 60, 0 };
}

// ── In ───────────────────────────────────────────────────────────────────────

TEST_CASE("embed midi: a host's note reaches the client as any port's note does, at the time of its frame",
          "[embed][midi]") {
    // Buffers that divide the engine's block, that do not, and that span several.
    for (uint32_t buffer : { 64u, 100u, 128u, 441u, 1000u }) {
        for (uint32_t frame : { 0u, 1u, 37u, buffer - 1u }) {
            INFO("a buffer of " << buffer << ", the note at its frame " << frame);
            Host host;
            host.wantMidi();
            host.render(buffer);
            const uint64_t at = host.frames + frame;
            REQUIRE(clockwork_embed_midi_in(host.h, kNoteOn, 3, frame) == CLOCKWORK_OK);
            host.render(buffer);
            host.render(buffer);
            int notes = 0;
            for (const auto& r : host.heard()) {
                if (r.address != "/clockwork/midi/in/note_on") continue;
                ++notes;
                CHECK(r.argString(0) == "daw");
                CHECK(r.argInt(1) == 1);
                CHECK(r.argInt(2) == 60);
                CHECK(r.argInt(3) == 100);
                const double want = kOrigin + static_cast<double>(at) / host.rate;
                CHECK(std::abs(arrivalTime(r) - want) < 0.5 / host.rate);
            }
            CHECK(notes == 1);
        }
    }
}

TEST_CASE("embed midi: several notes in one buffer arrive in the order of their frames, each with its own time",
          "[embed][midi]") {
    Host host;
    host.wantMidi();
    const uint64_t base = host.frames;
    const uint32_t at[] = { 3, 200, 200, 511 };
    for (uint32_t i = 0; i < 4; ++i) {
        const uint8_t note[3] = { 0x92, static_cast<uint8_t>(60 + i), 90 };
        REQUIRE(clockwork_embed_midi_in(host.h, note, 3, at[i]) == CLOCKWORK_OK);
    }
    REQUIRE(clockwork_embed_midi_in(host.h, kNoteOff, 3, 511) == CLOCKWORK_OK);
    host.render(512);
    host.render(512);
    std::vector<std::pair<int, double>> notes;
    int offs = 0;
    for (const auto& r : host.heard()) {
        if (r.address == "/clockwork/midi/in/note_on") { CHECK(r.argInt(1) == 3); notes.emplace_back(r.argInt(2), arrivalTime(r)); }
        if (r.address == "/clockwork/midi/in/note_off") ++offs;
    }
    REQUIRE(notes.size() == 4);
    CHECK(offs == 1);
    for (uint32_t i = 0; i < 4; ++i) {
        CHECK(notes[i].first == static_cast<int>(60 + i));
        CHECK(std::abs(notes[i].second - (kOrigin + static_cast<double>(base + at[i]) / host.rate)) < 0.5 / host.rate);
    }
}

TEST_CASE("embed midi: a host's note is said only to a client that asked for MIDI", "[embed][midi]") {
    Host host;
    host.render(256);
    host.heard();
    REQUIRE(clockwork_embed_midi_in(host.h, kNoteOn, 3, 0) == CLOCKWORK_OK);
    host.render(512);
    for (const auto& r : host.heard()) CHECK(r.address != "/clockwork/midi/in/note_on");
}

TEST_CASE("embed midi: what is not one short message, or comes from a host with no port, is refused", "[embed][midi]") {
    Host host;
    const uint8_t sysex[4] = { 0xF0, 1, 2, 0xF7 };
    const uint8_t data[2]  = { 60, 100 };
    CHECK(clockwork_embed_midi_in(host.h, sysex, 4, 0) == CLOCKWORK_E_ARG);
    CHECK(clockwork_embed_midi_in(host.h, data, 2, 0) == CLOCKWORK_E_ARG);
    CHECK(clockwork_embed_midi_in(host.h, kNoteOn, 2, 0) == CLOCKWORK_E_ARG);
    CHECK(clockwork_embed_midi_in(host.h, nullptr, 3, 0) == CLOCKWORK_E_ARG);
    CHECK(clockwork_embed_midi_in(host.h, kNoteOn, 0, 0) == CLOCKWORK_E_ARG);
    CHECK(clockwork_embed_midi_in(nullptr, kNoteOn, 3, 0) == CLOCKWORK_E_ARG);

    Host none(nullptr, nullptr);
    CHECK(clockwork_embed_midi_in(none.h, kNoteOn, 3, 0) == CLOCKWORK_E_ARG);
    Host outOnly(nullptr, "daw");
    CHECK(clockwork_embed_midi_in(outOnly.h, kNoteOn, 3, 0) == CLOCKWORK_E_ARG);

    // A name is one a port could have.
    CHECK(clockwork_embed_midi_ports(none.h, "", nullptr) == CLOCKWORK_E_ARG);
    CHECK(clockwork_embed_midi_ports(none.h, std::string(200, 'x').c_str(), nullptr) == CLOCKWORK_E_ARG);
    CHECK(clockwork_embed_midi_ports(nullptr, "daw", "daw") == CLOCKWORK_E_ARG);
}

TEST_CASE("embed midi: more notes than a render's store holds are refused and counted, and the rest arrive",
          "[embed][midi]") {
    Host host;
    host.wantMidi();
    uint32_t taken = 0, refused = 0;
    for (uint32_t i = 0; i < 2000; ++i) {
        const ClockworkStatus st = clockwork_embed_midi_in(host.h, kNoteOn, 3, i % 512);
        if (st == CLOCKWORK_OK) ++taken;
        else { CHECK(st == CLOCKWORK_E_FULL); ++refused; }
    }
    CHECK(taken >= 256u);
    CHECK(refused > 0u);
    CHECK(host.stats().in_dropped == refused);
    uint32_t heard = 0;
    for (int i = 0; i < 4; ++i) {
        host.render(512);
        for (const auto& r : host.heard()) heard += r.address == "/clockwork/midi/in/note_on";
    }
    CHECK(heard == taken);
    // And the store is free again.
    CHECK(clockwork_embed_midi_in(host.h, kNoteOn, 3, 0) == CLOCKWORK_OK);
}

// ── Out ──────────────────────────────────────────────────────────────────────
//
// A send for a time is held by the engine's timed store. A build without one
// (CLOCKWORK_SCHEDULER=OFF) refuses "/clockwork/schedule" out loud, so these
// cases, which place their sends at frames, are for a build that has it; what
// a build without it does is pinned below them.

#if CLOCKWORK_SCHEDULER

TEST_CASE("embed midi: a send for a time comes out in the render that holds it, at its frame", "[embed][midi]") {
    const std::initializer_list<uint32_t> buffers[] = {
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100 },
        { 512, 512, 512, 512 },
        { 441, 441, 441, 441, 441 },
        { 1, 7, 1000, 3, 1024, 13 },
        { 2048 },
    };
    for (const auto& sizes : buffers) {
        for (uint64_t frame : { 0ull, 1ull, 63ull, 64ull, 100ull, 777ull, 1500ull }) {
            INFO("buffers starting " << *sizes.begin() << ", the send for frame " << frame);
            Host host;
            const uint64_t at = host.frames + frame;
            host.sendAt(at, midiOut("note_on", "daw", { 1, 60, 100 }));
            const auto sent = host.renderAll(sizes);
            REQUIRE(sent.size() == 1);
            CHECK(sent[0].frame == at);
            CHECK(sent[0].bytes == std::vector<uint8_t>{ 0x90, 60, 100 });
            CHECK(host.stats().out_late == 0u);
            CHECK(host.stats().out_dropped == 0u);
        }
    }
}

TEST_CASE("embed midi: sends come out in the order of their times, a note's end after its start", "[embed][midi]") {
    Host host;
    host.render(256);
    const uint64_t base = host.frames;
    // Sent out of order, and two for one frame.
    host.sendAt(base + 900, midiOut("note_off", "daw", { 2, 64, 0 }));
    host.sendAt(base + 300, midiOut("note_on", "daw", { 2, 64, 80 }));
    host.sendAt(base + 300, midiOut("control_change", "daw", { 2, 7, 127 }));
    host.sendAt(base + 301, midiOut("pitch_bend", "daw", { 2, 8192 }));
    host.sendAt(base + 301, midiOut("program_change", "daw", { 16, 5 }));
    const auto sent = host.renderAll({ 512, 512, 512 });
    REQUIRE(sent.size() == 5);
    CHECK(sent[0].frame == base + 300);
    CHECK(sent[1].frame == base + 300);
    CHECK(sent[2].frame == base + 301);
    CHECK(sent[3].frame == base + 301);
    CHECK(sent[4].frame == base + 900);
    CHECK(sent[0].bytes == std::vector<uint8_t>{ 0x91, 64, 80 });
    CHECK(sent[1].bytes == std::vector<uint8_t>{ 0xB1, 7, 127 });
    CHECK(sent[2].bytes == std::vector<uint8_t>{ 0xE1, 0, 64 });
    CHECK(sent[3].bytes == std::vector<uint8_t>{ 0xCF, 5 });
    CHECK(sent[4].bytes == std::vector<uint8_t>{ 0x81, 64, 0 });
}

TEST_CASE("embed midi: a send with no time comes out at once and is not late; one whose time has passed is late",
          "[embed][midi]") {
    Host host;
    host.render(512);
    host.send(midiOut("note_on", "daw", { 1, 60, 100 }));
    auto sent = host.render(512);
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].frame < host.frames);
    CHECK(host.stats().out_late == 0u);

    // A second of audio ago.
    host.render(static_cast<uint32_t>(host.rate));
    const uint64_t before = host.frames;
    host.sendAt(0, midiOut("note_off", "daw", { 1, 60, 0 }));
    sent = host.render(512);
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].frame >= before);
    CHECK(sent[0].bytes == std::vector<uint8_t>{ 0x80, 60, 0 });
    CHECK(host.stats().out_late == 1u);
}

TEST_CASE("embed midi: a send to every channel is the message on each of the 16", "[embed][midi]") {
    Host host;
    host.sendAt(host.frames + 100, midiOut("note_on", "daw", { -1, 60, 100 }));
    const auto sent = host.renderAll({ 512 });
    REQUIRE(sent.size() == 16);
    for (uint8_t c = 0; c < 16; ++c) {
        CHECK(sent[c].frame == 100);
        CHECK(sent[c].bytes == std::vector<uint8_t>{ static_cast<uint8_t>(0x90 | c), 60, 100 });
    }
}

TEST_CASE("embed midi: a send to every port reaches the host's, and one to another port does not", "[embed][midi]") {
    Host host;
    host.sendAt(host.frames + 10, midiOut("note_on", "*", { 1, 61, 100 }));
    host.sendAt(host.frames + 20, midiOut("note_on", "some_other_port", { 1, 62, 100 }));
    host.sendAt(host.frames + 30, midiOut("note_on", "da", { 1, 63, 100 }));
    host.sendAt(host.frames + 40, midiOut("note_on", "daw2", { 1, 64, 100 }));
    const auto sent = host.renderAll({ 512 });
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].bytes == std::vector<uint8_t>{ 0x90, 61, 100 });
}

TEST_CASE("embed midi: a host with no port out is sent nothing", "[embed][midi]") {
    Host none(nullptr, nullptr);
    none.sendAt(none.frames + 10, midiOut("note_on", "*", { 1, 60, 100 }));
    CHECK(none.renderAll({ 512 }).empty());
    Host inOnly("daw", nullptr);
    inOnly.sendAt(inOnly.frames + 10, midiOut("note_on", "daw", { 1, 60, 100 }));
    CHECK(inOnly.renderAll({ 512 }).empty());
}

TEST_CASE("embed midi: more sends than a render's store holds are dropped and counted, and the rest come out",
          "[embed][midi]") {
    Host host;
    const uint32_t n = 400;
    // In several sends: one bundle of them all is more than a message may be.
    const uint64_t due = 4000;
    for (uint32_t i = 0; i < n; ++i) {
        host.sendAt(due, midiOut("note_on", "daw", { 1, static_cast<int32_t>(i % 128), 100 }));
        if (i % 16 == 15) host.render(64);
    }
    REQUIRE(host.frames < due);
    size_t out = 0;
    while (host.frames < 6000)
        for (const auto& s : host.render(512)) { CHECK(s.frame == due); ++out; }
    const auto stats = host.stats();
    CHECK(stats.out_dropped > 0u);
    CHECK(out + stats.out_dropped == n);
    // And the store is free again.
    host.sendAt(host.frames + 5, midiOut("note_on", "daw", { 1, 60, 100 }));
    CHECK(host.renderAll({ 512 }).size() == 1);
}

TEST_CASE("embed midi: what the host is not asked for stays for it, and a small array takes it in parts", "[embed][midi]") {
    Host host;
    for (int i = 0; i < 5; ++i) host.sendAt(host.frames + 50, midiOut("note_on", "daw", { 1, 60 + i, 100 }));
    std::vector<float> l(512), r(512);
    float* out[2] = { l.data(), r.data() };
    REQUIRE(clockwork_embed_render(host.h, out, 2, nullptr, 0, 512) == 512);
    ClockworkEmbedMidi events[2];
    CHECK(clockwork_embed_midi_out(host.h, events, 2) == 2);
    CHECK(events[0].bytes[1] == 60);
    CHECK(clockwork_embed_midi_out(host.h, events, 2) == 2);
    CHECK(events[0].bytes[1] == 62);
    CHECK(clockwork_embed_midi_out(host.h, events, 2) == 1);
    CHECK(events[0].bytes[1] == 64);
    CHECK(clockwork_embed_midi_out(host.h, events, 2) == 0);
    CHECK(clockwork_embed_midi_out(host.h, nullptr, 2) == 0);
    CHECK(clockwork_embed_midi_out(nullptr, events, 2) == 0);
}

TEST_CASE("embed midi: the core hands a tick's sends over once", "[embed][midi]") {
    Host host;
    host.sendAt(host.frames + 10, midiOut("note_on", "daw", { 1, 60, 100 }));
    ClockworkCore* core = clockwork_client_core(clockwork_embed_client(host.h));
    // Through the embed, which takes them after each tick: one, and the core then has none to hand over again.
    CHECK(host.renderAll({ 64 }).size() == 1);
    const ClockworkHostMidi* events = nullptr;
    CHECK(clockwork_host_midi_out(core, &events) == 0u);
    CHECK(clockwork_host_midi_out(core, nullptr) == 0u);
    CHECK(clockwork_host_midi_out(nullptr, &events) == 0u);
    CHECK(host.renderAll({ 512, 512 }).empty());
}

#else // no timed store

TEST_CASE("embed midi, no timed store: a send with no time still reaches the host's port, at once", "[embed][midi]") {
    Host host;
    host.render(512);
    host.send(midiOut("note_on", "daw", { 1, 60, 100 }));
    const auto sent = host.render(512);
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].bytes == std::vector<uint8_t>{ 0x90, 60, 100 });
    CHECK(host.stats().out_late == 0u);
    CHECK(host.stats().out_dropped == 0u);
}

TEST_CASE("embed midi, no timed store: a send for a time is refused to its client, and nothing reaches the host",
          "[embed][midi]") {
    Host host;
    host.render(512);
    host.heard();
    host.sendAt(host.frames + 100, midiOut("note_on", "daw", { 1, 60, 100 }));
    // Not sent at once in place of its time, and not kept: the client asked for a time and is told it has none.
    CHECK(host.renderAll({ 512, 512 }).empty());
    int refused = 0;
    for (const auto& r : host.heard())
        refused += r.address == "/clockwork/error" && r.argString(0) == "/clockwork/schedule";
    CHECK(refused == 1);
    CHECK(host.stats().out_late == 0u);
    CHECK(host.stats().out_dropped == 0u);
}

#endif // CLOCKWORK_SCHEDULER

// ── The port list ────────────────────────────────────────────────────────────

TEST_CASE("embed midi: a host's ports are in the port list", "[embed][midi]") {
    Host host("keys", "daw");
    host.render(256);
    host.heard();
    host.send(osc_test::message("/clockwork/midi/ports/list"));
    host.render(256);
    int replies = 0;
    for (const auto& r : host.heard()) {
        if (r.address != "/clockwork/midi/ports.reply") continue;
        ++replies;
        REQUIRE(r.argCount() == 6);
        CHECK(r.argInt(0) == 1);
        CHECK(r.argString(1) == "keys");
        CHECK(r.argInt(2) == 1);
        CHECK(r.argInt(3) == 1);
        CHECK(r.argString(4) == "daw");
        CHECK(r.argInt(5) == 1);
    }
    CHECK(replies == 1);

    // A host with none answers as it did: it has no port list of its own.
    Host none(nullptr, nullptr);
    none.render(256);
    none.heard();
    none.send(osc_test::message("/clockwork/midi/ports/list"));
    none.render(256);
    for (const auto& r : none.heard()) CHECK(r.address != "/clockwork/midi/ports.reply");
}

TEST_CASE("embed midi: a client that asks for MIDI is told the host's ports, and is not refused", "[embed][midi]") {
    Host host("keys", "daw");
    host.render(256);
    host.heard();
    host.send(osc_test::message("/clockwork/midi/notify/subscribe"));
    host.render(256);
    int notices = 0;
    for (const auto& r : host.heard()) {
        CHECK(r.address != "/clockwork/error");
        CHECK(r.address != "/clockwork/refused");
        if (r.address != "/clockwork/midi/ports") continue;
        ++notices;
        REQUIRE(r.argCount() == 6);
        CHECK(r.argString(1) == "keys");
        CHECK(r.argString(4) == "daw");
    }
    CHECK(notices == 1);
    host.send(osc_test::message("/clockwork/midi/notify/unsubscribe"));
    host.render(256);
    for (const auto& r : host.heard()) {
        CHECK(r.address != "/clockwork/error");
        CHECK(r.address != "/clockwork/refused");
        CHECK(r.address != "/clockwork/midi/ports");
    }
    REQUIRE(clockwork_embed_midi_in(host.h, kNoteOn, 3, 0) == CLOCKWORK_OK);
    host.render(256);
    for (const auto& r : host.heard()) CHECK(r.address != "/clockwork/midi/in/note_on");
}

TEST_CASE("embed midi: two engines keep two hosts' MIDI apart", "[embed][midi]") {
    Host a, b;
    a.wantMidi();
    b.wantMidi();
    REQUIRE(clockwork_embed_midi_in(a.h, kNoteOn, 3, 5) == CLOCKWORK_OK);
    b.send(midiOut("note_on", "daw", { 1, 72, 100 }));   // with no time: a build with no timed store sends it too
    const auto fromA = a.renderAll({ 512 });
    const auto fromB = b.renderAll({ 512 });
    CHECK(fromA.empty());
    REQUIRE(fromB.size() == 1);
    int heardA = 0, heardB = 0;
    for (const auto& r : a.heard()) heardA += r.address == "/clockwork/midi/in/note_on";
    for (const auto& r : b.heard()) heardB += r.address == "/clockwork/midi/in/note_on";
    CHECK(heardA == 1);
    CHECK(heardB == 0);
}

// ── MIDI outlets (clockwork_embed.h) ────────────────────────────────────────

namespace {

uint64_t newOutletGroup() {
    static uint64_t next = 0x4D4F0000u;
    return ++next;
}

// An engine of a clock group, whose host's MIDI port is "daw".
ClockworkEmbed* attachIn(uint64_t group) {
    ClockworkEmbedConfig c {};
    c.struct_bytes      = sizeof c;
    c.sample_rate       = lanes_test::kSampleRate;
    c.block_size        = lanes_test::kBufLength;
    c.input_channels    = lanes_test::kInChannels;
    c.output_channels   = lanes_test::kOutChannels;
    c.max_render_frames = 2048;
    c.time_origin_ntp   = kOrigin;
    c.clock_group       = group;
    ClockworkStatus st = CLOCKWORK_OK;
    ClockworkEmbed* h = clockwork_embed_attach(&c, &st);
    REQUIRE(h != nullptr);
    REQUIRE(clockwork_embed_midi_ports(h, "daw", "daw") == CLOCKWORK_OK);
    return h;
}

// `inner`, for an engine to hold to the time `ntp`.
osc_test::Packet scheduled(double ntp, const osc_test::Packet& inner) {
    osc_test::Builder w;
    w.begin("/clockwork/schedule")
        << osc::TimeTag(clockwork::Timetag::fromNtpSeconds(ntp).ntp())
        << osc::Blob(inner.ptr(), static_cast<osc::osc_bundle_element_size_t>(inner.size()));
    return w.end();
}

// A host with an engine and an outlet of one clock group. With each of its cycles it stamps and renders the engine
// and the outlet, either first. The engine is the first of its group to render, so the time of frame f of this
// host's count is kOrigin + f / rate in the engine and in the outlet. Nothing here hands the outlet anything: what
// it gets is what Clockwork copies of the messages the engine's client is sent.
struct OutletHost {
    using Sent = Host::Sent;
    uint64_t group = newOutletGroup();
    ClockworkEmbed* h = nullptr;
    ClockworkMidiOutlet* outlet = nullptr;
    double rate = lanes_test::kSampleRate;
    uint32_t frames = 64;     // a cycle
    uint64_t rendered = 0;
    bool outletFirst = false;
    int cycle = 0;
    std::vector<Sent> fromEngine, fromOutlet;

    explicit OutletHost(uint16_t channels, bool outletFirst_ = false, uint32_t frames_ = 64) : frames(frames_), outletFirst(outletFirst_) {
        h = attachIn(group);
        run(40, false);
        // made later than the engine, as a plugin added to a set is, with a clock start of its own
        ClockworkStatus st = CLOCKWORK_OK;
        outlet = clockwork_midi_outlet_join(group, rate, 5000.25, &st);
        REQUIRE(outlet != nullptr);
        clockwork_midi_outlet_set_channels(outlet, channels);
        run(8);
        REQUIRE(fromEngine.empty());
        REQUIRE(fromOutlet.empty());
    }
    ~OutletHost() {
        clockwork_midi_outlet_leave(outlet);
        clockwork_embed_close(h);
    }
    OutletHost(const OutletHost&) = delete;
    OutletHost& operator=(const OutletHost&) = delete;

    void renderEngine(double stamp) {
        REQUIRE(clockwork_embed_stamp(h, stamp) == CLOCKWORK_OK);
        std::vector<float> l(frames), r(frames);
        float* out[2] = { l.data(), r.data() };
        REQUIRE(clockwork_embed_render(h, out, 2, nullptr, 0, frames) == frames);
        ClockworkEmbedMidi events[8];
        for (uint32_t got; (got = clockwork_embed_midi_out(h, events, 8)) > 0;)
            for (uint32_t i = 0; i < got; ++i)
                fromEngine.push_back({ rendered + events[i].frame, std::vector<uint8_t>(events[i].bytes, events[i].bytes + events[i].length) });
    }
    void renderOutlet(double stamp) {
        ClockworkEmbedMidi events[64];
        const uint32_t got = clockwork_midi_outlet_render(outlet, stamp, frames, events, 64);
        for (uint32_t i = 0; i < got; ++i) {
            REQUIRE(events[i].frame < frames);
            fromOutlet.push_back({ rendered + events[i].frame, std::vector<uint8_t>(events[i].bytes, events[i].bytes + events[i].length) });
        }
    }
    void run(int cycles, bool withOutlet = true) {
        for (int k = 0; k < cycles; ++k, ++cycle) {
            const double stamp = 77.0 + cycle * (frames / rate);
            if (withOutlet && outletFirst) renderOutlet(stamp);
            renderEngine(stamp);
            if (withOutlet && !outletFirst) renderOutlet(stamp);
            rendered += frames;
        }
    }
    double timeOf(uint64_t frame) const {
        return clockwork::Timetag::fromNtpSeconds(kOrigin + static_cast<double>(frame) / rate).ntpSeconds();
    }
    // A message to the engine, as any client of it sends one.
    static ClockworkStatus sendTo(ClockworkEmbed* engine, const osc_test::Packet& p) {
        return clockwork_client_send(clockwork_embed_client(engine), p.ptr(), p.size(), 1);
    }
    void send(const osc_test::Packet& p) { REQUIRE(sendTo(h, p) == CLOCKWORK_OK); }
    // A channel message scheduled in the engine for the time of `frame` of this host's count, for `port`.
    void sendAt(uint64_t frame, uint8_t status, uint8_t a, uint8_t b, const char* port = "daw") {
        const char* kind = (status & 0xF0) == 0x90 ? "note_on" : (status & 0xF0) == 0x80 ? "note_off" : "control_change";
        send(scheduled(timeOf(frame), midiOut(kind, port, { (status & 0x0F) + 1, a, b })));
    }
    // "/clockwork/sched/flush", with a tag or with none.
    void flush(const char* tag = nullptr) {
        osc_test::Builder w;
        auto& m = w.begin("/clockwork/sched/flush");
        if (tag) m << tag;
        send(w.end());
    }
    ClockworkEmbedMidiStats stats() const {
        ClockworkEmbedMidiStats s {};
        s.struct_bytes = sizeof s;
        REQUIRE(clockwork_embed_midi_stats(h, &s) == CLOCKWORK_OK);
        return s;
    }
    std::vector<std::vector<uint8_t>> seen() {
        std::vector<std::vector<uint8_t>> all;
        ClockworkEmbedMidi m[64];
        const uint32_t n = clockwork_midi_outlet_seen(outlet, m, 64);
        for (uint32_t i = 0; i < n; ++i) all.emplace_back(m[i].bytes, m[i].bytes + m[i].length);
        return all;
    }
};

std::vector<uint64_t> framesOf(const std::vector<Host::Sent>& sent) {
    std::vector<uint64_t> f;
    for (const auto& s : sent) f.push_back(s.frame);
    return f;
}
std::vector<std::vector<uint8_t>> bytesOf(const std::vector<Host::Sent>& sent) {
    std::vector<std::vector<uint8_t>> b;
    for (const auto& s : sent) b.push_back(s.bytes);
    return b;
}
uint16_t on(std::initializer_list<int> channels) {
    uint16_t mask = 0;
    for (int c : channels) mask = static_cast<uint16_t>(mask | (1u << (c - 1)));
    return mask;
}
using Bytes = std::vector<std::vector<uint8_t>>;

} // namespace

TEST_CASE("midi outlet: a send with no time is copied for the first frame of its next render", "[embed][midi][outlet]") {
    OutletHost host(on({ 3 }));
    host.send(midiOut("note_on", "daw", { 3, 64, 100 }));
    host.send(midiOut("note_on", "daw", { 10, 65, 100 }));
    const uint64_t next = host.rendered;
    host.run(2);
    CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x92, 64, 100 } });
    CHECK(framesOf(host.fromOutlet) == std::vector<uint64_t> { next });
    CHECK(host.fromEngine.size() == 2);
    CHECK(clockwork_midi_outlet_counts(host.outlet).late == 0);
}

// The rest place their sends with "/clockwork/schedule", which a build with no timed store refuses.
#if CLOCKWORK_SCHEDULER

TEST_CASE("midi outlet: a message scheduled in an engine on its channel leaves it on the frame the engine gives it, whichever is rendered first",
          "[embed][midi][outlet]") {
    for (const uint32_t frames : { 64u, 100u, 32u, 128u, 512u }) {
        for (const bool outletFirst : { false, true }) {
            INFO(frames << " frames a cycle, the outlet rendered " << (outletFirst ? "first" : "second"));
            OutletHost host(on({ 3 }), outletFirst, frames);
            const uint64_t from = host.rendered + 4 * frames;
            // on a cycle's first frame, on its last, and anywhere
            const uint64_t at[] = { from, from + frames - 1, from + frames + 17, from + 3 * frames + 5, from + 9 * frames };
            for (const uint64_t f : at) {
                host.sendAt(f, 0x92, 60, 100);
                host.sendAt(f, 0x99, 72, 90);
            }
            host.run(20);
            CHECK(bytesOf(host.fromOutlet) == Bytes(5, { 0x92, 60, 100 }));
            CHECK(framesOf(host.fromOutlet) == std::vector<uint64_t>(std::begin(at), std::end(at)));
            // the engine's own output is as it is with no outlet: both channels, on the same frames
            REQUIRE(host.fromEngine.size() == 10);
            for (size_t i = 0; i < 5; ++i) {
                CHECK(host.fromEngine[2 * i].frame == at[i]);
                CHECK(host.fromEngine[2 * i + 1].frame == at[i]);
            }
            const ClockworkMidiOutletCounts counts = clockwork_midi_outlet_counts(host.outlet);
            CHECK(counts.late == 0);
            CHECK(counts.dropped == 0);
            CHECK(host.stats().outlet_dropped == 0);
        }
    }
}

TEST_CASE("midi outlet: it sends the channels it is set to, each with its channel, and no other", "[embed][midi][outlet]") {
    OutletHost host(0);
    CHECK(clockwork_midi_outlet_channels(host.outlet) == 0);
    uint64_t f = host.rendered + 200;
    host.sendAt(f, 0x92, 60, 100);
    host.run(8);
    CHECK(host.fromOutlet.empty());
    CHECK(bytesOf(host.fromEngine) == Bytes { { 0x92, 60, 100 } });

    clockwork_midi_outlet_set_channels(host.outlet, on({ 3, 10, 16 }));
    CHECK(clockwork_midi_outlet_channels(host.outlet) == on({ 3, 10, 16 }));
    f = host.rendered + 200;
    for (const uint8_t status : { 0x90, 0x92, 0x99, 0x9A, 0x9F }) host.sendAt(f += 10, status, 60, 100);
    host.sendAt(f += 10, 0xB2, 7, 99);
    host.run(8);
    CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x92, 60, 100 }, { 0x99, 60, 100 }, { 0x9F, 60, 100 }, { 0xB2, 7, 99 } });
    CHECK(host.fromEngine.size() == 7);
}

TEST_CASE("midi outlet: it copies what is for the host's port or for every port, in each form an engine takes a send in", "[embed][midi][outlet]") {
    OutletHost host(on({ 3, 10 }));
    // for every port, and for every channel: one copy for each channel it is set to
    uint64_t f = host.rendered + 200;
    host.sendAt(f, 0x92, 60, 100, "*");
    host.send(scheduled(host.timeOf(f + 10), midiOut("note_on", "daw", { -1, 61, 100 })));
    // for another port: the engine's host is not sent it, and nor is the outlet
    host.sendAt(f + 20, 0x92, 62, 100, "iac");
    // not a channel message, and not a send at all
    host.send(scheduled(host.timeOf(f + 30), midiOut("clock", "daw", {})));
    host.send(scheduled(host.timeOf(f + 30), midiOut("raw", "daw", { 0xF8 })));
    {
        osc_test::Builder w;
        w.begin("/clockwork/osc/send") << "localhost" << 4560;
        const osc_test::Packet other = w.end();
        clockwork_client_send(clockwork_embed_client(host.h), other.ptr(), other.size(), 1);
    }
    host.run(8);
    CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x92, 60, 100 }, { 0x92, 61, 100 }, { 0x99, 61, 100 } });
    CHECK(framesOf(host.fromOutlet) == std::vector<uint64_t> { f, f + 10, f + 10 });

    // a send with no time is for now: the first frame of the outlet's next render, and not late
    host.fromOutlet.clear();
    host.send(midiOut("note_on", "daw", { 3, 64, 100 }));
    const uint64_t next = host.rendered;
    host.run(2);
    CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x92, 64, 100 } });
    CHECK(framesOf(host.fromOutlet) == std::vector<uint64_t> { next });
    CHECK(clockwork_midi_outlet_counts(host.outlet).late == 0);

    // a send's own time, scheduled or not, is the time its copy is for
    host.fromOutlet.clear();
    f = host.rendered + 100;
    {
        osc_test::Builder w;
        w.begin("/clockwork/midi/out/note_on") << "daw" << 3 << 65 << 100 << osc::TimeTag(clockwork::Timetag::fromNtpSeconds(host.timeOf(f)).ntp());
        host.send(w.end());
    }
    host.run(4);
    CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x92, 65, 100 } });
    CHECK(framesOf(host.fromOutlet) == std::vector<uint64_t> { f });
    CHECK(clockwork_midi_outlet_counts(host.outlet).late == 0);
}

TEST_CASE("midi outlet: a flush of what an engine holds for its clients discards the copies that have not yet come out", "[embed][midi][outlet]") {
    OutletHost host(on({ 3 }));
    host.sendAt(host.rendered + 100, 0x92, 60, 100);
    host.sendAt(host.rendered + 4000, 0x92, 61, 100);
    host.run(8);
    CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x92, 60, 100 } });
    // a flush of another tag's is not of these
    host.flush("synth");
    host.flush("default");
    // sent since the flush: it comes out
    host.sendAt(host.rendered + 4200, 0x92, 62, 100);
    host.run(100);
    CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x92, 60, 100 }, { 0x92, 62, 100 } });
    CHECK(bytesOf(host.fromEngine) == Bytes { { 0x92, 60, 100 }, { 0x92, 62, 100 } });

    // with no tag it is the same flush
    host.sendAt(host.rendered + 4000, 0x92, 63, 100);
    host.flush();
    host.run(100);
    CHECK(host.fromOutlet.size() == 2);

    // of another tag's alone, the copy stays, as the engine's own does
    host.sendAt(host.rendered + 400, 0x92, 64, 100);
    host.flush("synth");
    host.run(20);
    CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x92, 60, 100 }, { 0x92, 62, 100 }, { 0x92, 64, 100 } });
    CHECK(host.fromEngine.size() == 3);
}

TEST_CASE("midi outlet: it takes its channels from every engine of its group, and from no other group's", "[embed][midi][outlet]") {
    OutletHost host(on({ 3 }));
    ClockworkEmbed* second = attachIn(host.group);
    ClockworkEmbed* stranger = attachIn(newOutletGroup());
    const double at = host.timeOf(host.rendered + 300);
    host.send(scheduled(at, midiOut("note_on", "daw", { 3, 60, 100 })));
    REQUIRE(OutletHost::sendTo(second, scheduled(at + 0.001, midiOut("note_on", "daw", { 3, 64, 100 }))) == CLOCKWORK_OK);
    REQUIRE(OutletHost::sendTo(stranger, scheduled(at, midiOut("note_on", "daw", { 3, 67, 100 }))) == CLOCKWORK_OK);
    host.run(12);
    CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x92, 60, 100 }, { 0x92, 64, 100 } });
    // an engine that goes takes with it what it had sent that has not come out, and leaves the other's
    host.send(scheduled(at + 0.5, midiOut("note_on", "daw", { 3, 60, 100 })));
    REQUIRE(OutletHost::sendTo(second, scheduled(at + 0.5, midiOut("note_on", "daw", { 3, 64, 100 }))) == CLOCKWORK_OK);
    clockwork_embed_close(second);
    host.run(600);
    CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x92, 60, 100 }, { 0x92, 64, 100 }, { 0x92, 60, 100 } });
    clockwork_embed_close(stranger);
}

TEST_CASE("midi outlet: copies beyond what it holds are counted, for it and for the engine they were sent to", "[embed][midi][outlet]") {
    OutletHost host(on({ 3 }));
    const double at = host.timeOf(host.rendered + 64 * 60);
    const osc_test::Packet note = scheduled(at, midiOut("note_on", "daw", { 3, 60, 100 }));
    // the engine takes them in as they come, and the outlet is not rendered: it holds 1024
    uint32_t sent = 0;
    for (int batch = 0; batch < 15; ++batch) {
        for (int i = 0; i < 100; ++i) sent += OutletHost::sendTo(host.h, note) == CLOCKWORK_OK ? 1u : 0u;
        host.run(1, false);
    }
    REQUIRE(sent == 1500);
    CHECK(clockwork_midi_outlet_counts(host.outlet).dropped == 476);
    CHECK(host.stats().outlet_dropped == 476);
    host.run(80);
    CHECK(host.fromOutlet.size() == 1024);
    // 64 a render is all this host takes: the first 64 came out on their frame, and the rest in the renders after
    CHECK(clockwork_midi_outlet_counts(host.outlet).late == 960);
}

// A little over a second of the group's clock, in cycles of 64 frames: past it, an outlet that is not rendered is idle.
static constexpr int kPastIdle = 800;

TEST_CASE("midi outlet: one its host stops rendering misses what is sent, and rendered again ends its notes and sends none of it", "[embed][midi][outlet]") {
    for (const bool outletFirst : { false, true }) {
        INFO("the outlet rendered " << (outletFirst ? "first" : "second"));
        OutletHost host(on({ 3 }), outletFirst);
        host.sendAt(host.rendered + 100, 0x92, 60, 100);
        host.run(8);
        REQUIRE(bytesOf(host.fromOutlet) == Bytes { { 0x92, 60, 100 } });
        // the host says nothing; and more is sent than an outlet holds
        host.run(kPastIdle, false);
        for (int i = 0; i < 1500; ++i) {
            host.sendAt(host.rendered + 100, 0x92, 61, 100);
            host.run(1, false);
        }
        CHECK(clockwork_midi_outlet_counts(host.outlet).dropped == 0);
        CHECK(clockwork_midi_outlet_counts(host.outlet).missed == 1500);
        CHECK(host.stats().outlet_dropped == 0);
        CHECK(host.stats().outlet_missed == 1500);
        CHECK(host.stats().outlets_idle == 1);

        host.fromOutlet.clear();
        host.run(8);
        CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x82, 60, 0 } });

        host.fromOutlet.clear();
        const uint64_t f = host.rendered + 200;
        host.sendAt(f, 0x92, 62, 100);
        host.run(8);
        CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x92, 62, 100 } });
        CHECK(framesOf(host.fromOutlet) == std::vector<uint64_t> { f });
        CHECK(host.stats().outlets_idle == 0);
        CHECK(host.stats().outlet_missed == 1500);
        CHECK(clockwork_midi_outlet_counts(host.outlet).late == 0);
    }
}

TEST_CASE("midi outlet: of what it held as it went idle, what is due goes and what is for later comes out at its time", "[embed][midi][outlet]") {
    OutletHost host(on({ 3 }));
    const uint64_t later = host.rendered + 64u * static_cast<uint64_t>(kPastIdle + 100);
    host.sendAt(host.rendered + 200, 0x92, 60, 100);
    host.sendAt(later, 0x92, 61, 100);
    host.send(midiOut("note_on", "daw", { 3, 62, 100 }));
    host.run(kPastIdle, false);
    host.run(200);
    CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x92, 61, 100 } });
    CHECK(framesOf(host.fromOutlet) == std::vector<uint64_t> { later });
    CHECK(clockwork_midi_outlet_counts(host.outlet).missed == 2);
    CHECK(clockwork_midi_outlet_counts(host.outlet).late == 0);
}

TEST_CASE("midi outlet: one whose host says it is idle misses what is sent from then until its next render", "[embed][midi][outlet]") {
    OutletHost host(on({ 3 }));
    host.sendAt(host.rendered + 100, 0x92, 60, 100);
    host.run(8);
    clockwork_midi_outlet_idle(host.outlet);
    host.sendAt(host.rendered + 100, 0x92, 61, 100);
    host.run(4, false);
    CHECK(host.stats().outlet_missed == 1);
    CHECK(host.stats().outlets_idle == 1);
    host.fromOutlet.clear();
    host.run(8);
    CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x82, 60, 0 } });
    host.sendAt(host.rendered + 100, 0x92, 62, 100);
    host.run(8);
    CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x82, 60, 0 }, { 0x92, 62, 100 } });
    CHECK(host.stats().outlets_idle == 0);
}

TEST_CASE("midi outlet: one rendered a little behind the engines is not idle, and sends all it was sent", "[embed][midi][outlet]") {
    OutletHost host(on({ 3 }));
    for (int i = 0; i < 20; ++i) {
        host.sendAt(host.rendered + 100, 0x92, static_cast<uint8_t>(40 + i), 100);
        host.run(10, false);
    }
    CHECK(host.stats().outlets_idle == 0);
    host.run(8);
    CHECK(host.fromOutlet.size() == 20);
    CHECK(clockwork_midi_outlet_counts(host.outlet).missed == 0);
    CHECK(clockwork_midi_outlet_counts(host.outlet).late == 20);
}

TEST_CASE("midi outlet: after it was idle it ends every note it left sounding, once, and no other, however few a render takes", "[embed][midi][outlet]") {
    OutletHost host(on({ 3, 4 }));
    for (uint8_t n = 0; n < 100; ++n) host.sendAt(host.rendered + 100 + 64u * (n / 50u), 0x92, n, 100);
    host.run(8);
    // on channel 4, notes that have ended: by a note off, by a note on of velocity 0, and by All Notes Off
    const auto send = [&host](const char* kind, int32_t a, int32_t b) { host.send(midiOut(kind, "daw", { 4, a, b })); host.run(1); };
    send("note_on", 70, 100);
    send("note_off", 70, 0);
    send("note_on", 71, 100);
    send("note_on", 71, 0);
    send("note_on", 72, 100);
    send("control_change", 123, 0);
    REQUIRE(host.fromOutlet.size() == 106);
    host.run(kPastIdle, false);
    host.fromOutlet.clear();
    host.run(12);   // this host takes 64 a render
    Bytes ends;
    for (uint8_t n = 0; n < 100; ++n) ends.push_back({ 0x82, n, 0 });
    CHECK(bytesOf(host.fromOutlet) == ends);
}

TEST_CASE("midi outlet: a note whose note off was lost ends when that was due, and what is sent next comes out on its frame", "[embed][midi][outlet]") {
    OutletHost host(on({ 3 }));
    for (const uint8_t note : { uint8_t { 60 }, uint8_t { 61 } }) host.sendAt(host.rendered + 100, 0x92, note, 100);
    host.run(8);
    host.fromOutlet.clear();
    // more than it holds, sent while it is rendered; the last of them is the note off of one of the two notes
    const uint64_t due = host.rendered + 64 * 40;
    for (int batch = 0; batch < 15; ++batch) {
        for (int i = 0; i < 100; ++i) host.sendAt(due, 0xB2, 1, static_cast<uint8_t>(i));
        host.run(1);
    }
    host.sendAt(due, 0x82, 60, 0);
    host.run(1);
    CHECK(clockwork_midi_outlet_counts(host.outlet).dropped == 477);
    CHECK(host.stats().outlet_dropped == 477);
    CHECK(host.fromOutlet.empty());
    host.run(60);   // this host takes 64 a render
    REQUIRE(host.fromOutlet.size() == 1025);
    CHECK(bytesOf(host.fromOutlet).back() == Bytes::value_type { 0x82, 60, 0 });

    host.fromOutlet.clear();
    const uint64_t f = host.rendered + 200;
    host.sendAt(f, 0x92, 62, 100);
    host.run(8);
    CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x92, 62, 100 } });
    CHECK(framesOf(host.fromOutlet) == std::vector<uint64_t> { f });
}

TEST_CASE("midi outlet: a note it held as it went idle ends when the note off it missed was due", "[embed][midi][outlet]") {
    OutletHost host(on({ 3 }));
    const uint64_t start = host.rendered + 64u * static_cast<uint64_t>(kPastIdle + 100), end = start + 64 * 20;
    host.sendAt(start, 0x92, 60, 100);
    host.run(kPastIdle, false);
    host.sendAt(end, 0x82, 60, 0);
    host.run(200);
    CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x92, 60, 100 }, { 0x82, 60, 0 } });
    const std::vector<uint64_t> frames = framesOf(host.fromOutlet);
    REQUIRE(frames.size() == 2);
    CHECK(frames[0] == start);
    CHECK(frames[1] >= end);
    CHECK(frames[1] <= end + 2 * 64);
}

TEST_CASE("midi outlet: watched, it is told of every channel as each message's time comes, and unwatched of none", "[embed][midi][outlet]") {
    OutletHost host(on({ 3 }));
    host.sendAt(host.rendered + 100, 0x99, 59, 100);
    host.run(8);
    CHECK(host.seen().empty());
    clockwork_midi_outlet_watch(host.outlet, 1);
    const uint64_t from = host.rendered + 128;
    for (int i = 0; i < 4; ++i) {
        host.sendAt(from + 300 * i, 0x92, 60, 100);
        host.sendAt(from + 300 * i, 0x99, 72, 90);
    }
    host.fromOutlet.clear();
    Bytes told;
    for (int cycle = 0; cycle < 30; ++cycle) {
        host.run(1);
        for (auto& m : host.seen()) told.push_back(m);
        // by the end of a cycle it has been told of what it sent in it, and of no more of its channel
        CHECK(std::count(told.begin(), told.end(), std::vector<uint8_t> { 0x92, 60, 100 }) == static_cast<std::ptrdiff_t>(host.fromOutlet.size()));
    }
    CHECK(bytesOf(host.fromOutlet) == Bytes(4, { 0x92, 60, 100 }));
    Bytes both;
    for (int i = 0; i < 4; ++i) {
        both.push_back({ 0x92, 60, 100 });
        both.push_back({ 0x99, 72, 90 });
    }
    CHECK(told == both);
    // a flush: what it has not been told of yet is forgotten
    host.sendAt(host.rendered + 3000, 0x99, 61, 100);
    host.run(4);
    host.flush("default");
    host.run(80);
    CHECK(host.seen().empty());
    // and nothing of what was sent while it was not watched
    clockwork_midi_outlet_watch(host.outlet, 0);
    host.sendAt(host.rendered + 100, 0x92, 62, 100);
    host.run(8);
    clockwork_midi_outlet_watch(host.outlet, 1);
    CHECK(host.seen().empty());
}

TEST_CASE("midi outlet: a rate change is taken, and what is not an outlet is refused", "[embed][midi][outlet]") {
    ClockworkStatus st = CLOCKWORK_OK;
    CHECK(clockwork_midi_outlet_join(0, 48000.0, 0.0, &st) == nullptr);
    CHECK(st == CLOCKWORK_E_ARG);
    CHECK(clockwork_midi_outlet_join(newOutletGroup(), 0.0, 0.0, &st) == nullptr);
    ClockworkEmbedMidi events[4];
    CHECK(clockwork_midi_outlet_render(nullptr, 1.0, 64, events, 4) == 0);
    CHECK(clockwork_midi_outlet_seen(nullptr, events, 4) == 0);
    CHECK(clockwork_midi_outlet_channels(nullptr) == 0);
    CHECK(clockwork_midi_outlet_rate(nullptr, 48000.0) == CLOCKWORK_E_ARG);
    clockwork_midi_outlet_leave(nullptr);
    clockwork_midi_outlet_set_channels(nullptr, 1);
    clockwork_midi_outlet_watch(nullptr, 1);

    OutletHost host(0xFFFF);
    CHECK(clockwork_midi_outlet_rate(host.outlet, host.rate) == CLOCKWORK_OK);
    CHECK(clockwork_midi_outlet_rate(host.outlet, 0.0) == CLOCKWORK_E_ARG);
    CHECK(clockwork_midi_outlet_rate(host.outlet, 96000.0) == CLOCKWORK_OK);
    // it still renders: on the group's clock again after the cycles a member takes to find its place
    host.run(8);
    CHECK(clockwork_midi_outlet_rate(host.outlet, host.rate) == CLOCKWORK_OK);
    host.run(8);
    host.sendAt(host.rendered + 200, 0x92, 60, 100);
    host.run(12);
    CHECK(bytesOf(host.fromOutlet) == Bytes { { 0x92, 60, 100 } });
}

TEST_CASE("midi outlet: an engine with no clock group, or whose host has no MIDI port, sends an outlet nothing", "[embed][midi][outlet]") {
    OutletHost host(0xFFFF);
    // an engine of the outlet's group whose host has named no port
    ClockworkEmbedConfig c {};
    c.struct_bytes      = sizeof c;
    c.sample_rate       = lanes_test::kSampleRate;
    c.block_size        = lanes_test::kBufLength;
    c.input_channels    = lanes_test::kInChannels;
    c.output_channels   = lanes_test::kOutChannels;
    c.max_render_frames = 2048;
    c.time_origin_ntp   = kOrigin;
    c.clock_group       = host.group;
    ClockworkStatus st = CLOCKWORK_OK;
    ClockworkEmbed* portless = clockwork_embed_attach(&c, &st);
    REQUIRE(portless != nullptr);
    const osc_test::Packet note = scheduled(host.timeOf(host.rendered + 200), midiOut("note_on", "daw", { 3, 60, 100 }));
    const osc_test::Packet every = scheduled(host.timeOf(host.rendered + 200), midiOut("note_on", "*", { 3, 61, 100 }));
    CHECK(OutletHost::sendTo(portless, note) == CLOCKWORK_OK);
    CHECK(OutletHost::sendTo(portless, every) == CLOCKWORK_OK);
    // and one with a port and no group
    Host alone;
    alone.send(note);
    host.run(12);
    CHECK(host.fromOutlet.empty());
    clockwork_embed_close(portless);
}

#endif // CLOCKWORK_SCHEDULER
