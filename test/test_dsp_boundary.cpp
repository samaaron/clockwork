// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025-2026 Sam Aaron
/*
 * test_dsp_boundary.cpp — the message half of src/dsp_api.h, driven end to end.
 *
 * test_audio_path.cpp pins the sample half: bytes written by dsp_process
 * arriving at the hardware join. This file pins the other direction and the
 * declaration that governs it:
 *
 *   - a message crossing the boundary and a reply coming back. "/dummy/ping" goes
 *     in the IN ring, out through clockwork's classifier and default route
 *     to dsp_osc(), and the DSP answers through DspHost::emit_osc with the
 *     token it was handed — which must arrive on the RT egress ring, routed
 *     to that same token. Nothing in that chain is a clockwork type: the boundary
 *     carries a uint32 token in and a uint32 token out, never an engine
 *     struct or a function pointer.
 *
 *   - dsp_describe(), and the one branch it governs. holds_schedule is read
 *     once at boot and decides where a timed message waits; the placeholder
 *     declares zero, so clockwork holds it, which is what the scheduled case
 *     below observes.
 *
 * The reply is asserted for its ORIGIN as well as its address: the token
 * is how the client tells which request an answer is to, and a
 * "did /dummy/pong come back?" assertion cannot see one that lost it.
 */
#include "LanesFixture.h"
#include "OscTestUtils.h"

#include "lanes/lanes.h"
#include "shared_memory.h"   // EgressRoute
#include "dsp_api.h"
#include "clock/clock_math.h"

#include <catch2/catch_test_macros.hpp>
#include <cstring>
#include "clock/timetag.h"

#include <cstdint>
#include <string>
#include <catch2/catch_approx.hpp>
#include <algorithm>

using Catch::Approx;
#include <vector>

namespace {

// A token that is not 0, because 0 means "broadcast" and would make the
// routing assertion below vacuous.
constexpr uint32_t kClient = 0x5eed;

const lanes_test::EgressFrame* findAddress(
    const std::vector<lanes_test::EgressFrame>& frames, const char* address) {
    for (const auto& f : frames) {
        if (osc_test::parseAddress(f.data.data(),
                                   static_cast<uint32_t>(f.data.size())) == address)
            return &f;
    }
    return nullptr;
}

} // namespace

TEST_CASE("dsp boundary: a message crosses the boundary and its reply comes back",
          "[boundary][lanes]") {
    lanes_test::boot();
    lanes_test::drainRt();   // start from a clean egress ring

    const auto ping = osc_test::message("/dummy/ping");
    REQUIRE(lanes_test::ingress(ping.ptr(), ping.size(), kClient));

    // Written before the tick, so this tick drains it, dispatches it and
    // writes the reply — one block, no polling.
    const auto frames = lanes_test::tickUntil(4, "/dummy/pong");
    const auto* pong  = findAddress(frames, "/dummy/pong");

    REQUIRE(pong != nullptr);
    // DspHost::emit_osc was called with the token dsp_osc() was given, and
    // the frame carries it.
    CHECK(pong->token == kClient);
}

TEST_CASE("dsp boundary: the clock snapshot is answered on the audio thread",
          "[boundary][lanes][clock]") {
    // A caller that wants the clock the CURRENT BLOCK is rendered against
    // cannot wait for a control-thread hop, so this verb is answered inline on
    // the audio thread from the published mirror.
    //
    // One reply, not six: bpm and beat origin only mean anything together, and
    // a client assembling them from separate answers can catch a tempo change
    // between two of them.
    lanes_test::boot();
    lanes_test::drainRt();

    const auto ask = osc_test::message("/clockwork/clock/state/get");
    REQUIRE(lanes_test::ingress(ask.ptr(), ask.size(), kClient));

    const auto frames = lanes_test::tickUntil(4, "/clockwork/clock/state.reply");
    const auto* reply = findAddress(frames, "/clockwork/clock/state.reply");
    REQUIRE(reply != nullptr);
    CHECK(reply->token == kClient);   // Clockwork's own answer carries the asker's token

    const auto r = osc_test::parseReply(reply->data.data(),
                                        static_cast<uint32_t>(reply->data.size()));
    // A running clock: a tempo that is a tempo, and a meter that is a meter.
    CHECK(r.argDouble(0) > 0.0);         // bpm
    CHECK(r.argInt(5) > 0);              // meter_num
    CHECK(r.argInt(6) > 0);              // meter_den

    // The DSP never saw it — the prefix decided that before the guest was
    // consulted, which is what makes this clockwork's answer and not scsynth's.
    for (const auto& f : frames)
        CHECK(osc_test::parseAddress(f.data.data(),
                                     static_cast<uint32_t>(f.data.size())) != "/dummy/pong");
}

// ── A wait for the clock to settle ──────────────────────────────────────────
//
// What a client schedules while the clock's anchor settles lands off by the move
// the settle makes (clock/TimeSource.h). /clockwork/clock/settled/wait [i id] is
// answered /clockwork/clock/settled/wait.reply [i id] [i move_us] [i blocks] once
// the clock has settled: on the block its settle ends, or on the block that takes
// the ask when it already has. Each case runs a core of its own (a Lane), whose
// clock is anchored at the case's first block: on its own lockstep timeline a
// settle moves it by nothing and ends on the window's last block.

namespace {

const lanes_test::EgressFrame* settledAnswer(const std::vector<lanes_test::EgressFrame>& frames, int32_t id) {
    for (const auto& f : frames) {
        if (osc_test::parseAddress(f.data.data(), static_cast<uint32_t>(f.data.size()))
            != "/clockwork/clock/settled/wait.reply") continue;
        if (osc_test::parseReply(f.data.data(), static_cast<uint32_t>(f.data.size())).argInt(0) == id) return &f;
    }
    return nullptr;
}

uint32_t metricOf(const lanes_test::Lane& lane, size_t fieldOffset) {
    uint32_t word = 0;
    REQUIRE(lane.metricWord(static_cast<uint32_t>(fieldOffset / sizeof(uint32_t)), word));
    return word;
}

// The clock settled, as the metrics say: on the anchor it was made on last.
bool settledByMetrics(const lanes_test::Lane& lane) {
    const uint32_t anchors = metricOf(lane, offsetof(PerformanceMetrics, clock_anchors));
    return anchors > 0 && metricOf(lane, offsetof(PerformanceMetrics, clock_settles)) == anchors;
}

// Blocks until the clock says it has settled, each checked for the answer to `id`: none while it has not, and
// on the block it does, that answer. Returns the answer's frame, the blocks taken in `blocks`.
lanes_test::EgressFrame tickUntilSettled(lanes_test::Lane& lane, int32_t id, uint32_t& blocks) {
    blocks = 0;
    while (blocks < 4 * clockwork::kAnchorSettleBlocks) {
        lane.tick();
        ++blocks;
        const auto frames = lane.drainRt();
        const auto* answer = settledAnswer(frames, id);
        if (!settledByMetrics(lane)) {
            CHECK(answer == nullptr);
            continue;
        }
        REQUIRE(answer != nullptr);
        return *answer;
    }
    FAIL("the clock never settled");
    return {};
}

}  // namespace

TEST_CASE("dsp boundary: a wait for the clock to settle is answered on the block its settle ends, to the asker, "
          "with how far it moved and in how many blocks; asked when settled, at once",
          "[boundary][lanes][clock][settled]") {
    lanes_test::Lane lane;
    const auto ask = osc_test::message("/clockwork/clock/settled/wait", 11);
    REQUIRE(lane.ingress(ask.ptr(), ask.size(), kClient));
    uint32_t blocks = 0;
    const auto answer = tickUntilSettled(lane, 11, blocks);
    CHECK(blocks == clockwork::kAnchorSettleBlocks);
    CHECK(answer.token == kClient);
    const auto r = osc_test::parseReply(answer.data.data(), static_cast<uint32_t>(answer.data.size()));
    REQUIRE(r.argCount() == 3);
    CHECK(r.argInt(1) == 0);                                                        // moved by nothing
    CHECK(r.argInt(2) == static_cast<int32_t>(clockwork::kAnchorSettleBlocks));     // in the window's blocks
    // The metrics say the same, from that block.
    CHECK(static_cast<int32_t>(metricOf(lane, offsetof(PerformanceMetrics, clock_settle_move_us))) == 0);
    CHECK(metricOf(lane, offsetof(PerformanceMetrics, clock_settle_blocks)) == clockwork::kAnchorSettleBlocks);

    // Settled: an ask is answered by the block that takes it.
    const auto again = osc_test::message("/clockwork/clock/settled/wait", 12);
    REQUIRE(lane.ingress(again.ptr(), again.size(), kClient));
    lane.tick();
    const auto frames = lane.drainRt();
    const auto* now = settledAnswer(frames, 12);
    REQUIRE(now != nullptr);
    CHECK(now->token == kClient);
}

TEST_CASE("dsp boundary: once the clock has anchored again, a wait is for the new settle, never answered from "
          "the old one", "[boundary][lanes][clock][settled]") {
    lanes_test::Lane lane;
    uint32_t blocks = 0;
    const auto first = osc_test::message("/clockwork/clock/settled/wait", 21);
    REQUIRE(lane.ingress(first.ptr(), first.size(), kClient));
    tickUntilSettled(lane, 21, blocks);
    const uint32_t anchors = metricOf(lane, offsetof(PerformanceMetrics, clock_anchors));

    // The host's audio comes back over the same memory (a device changed, a page's worklet made again): the clock
    // is anchored afresh at the next block, and an ask that block takes waits for that anchor's own settle.
    lane.comeBack();
    const auto ask = osc_test::message("/clockwork/clock/settled/wait", 22);
    REQUIRE(lane.ingress(ask.ptr(), ask.size(), kClient));
    const auto answer = tickUntilSettled(lane, 22, blocks);
    CHECK(metricOf(lane, offsetof(PerformanceMetrics, clock_anchors)) == anchors + 1);
    CHECK(blocks == clockwork::kAnchorSettleBlocks);
    CHECK(answer.token == kClient);
}

TEST_CASE("dsp boundary: the waits held for the clock to settle are a fixed few: one more is refused, and those "
          "held are all answered", "[boundary][lanes][clock][settled]") {
    lanes_test::Lane lane;
    const auto ask = [&](int32_t id) {
        const auto m = osc_test::message("/clockwork/clock/settled/wait", id);
        REQUIRE(lane.ingress(m.ptr(), m.size(), kClient + static_cast<uint32_t>(id)));
    };
    for (int32_t id = 0; id < static_cast<int32_t>(clockwork::kSettledWaits); ++id) ask(id);
    ask(static_cast<int32_t>(clockwork::kSettledWaits));   // one more than are held
    lane.tick();   // the anchor's block: unsettled, so each is held, and the last refused
    const auto frames = lane.drainRt();
    const lanes_test::EgressFrame* refusal = findAddress(frames, "/clockwork/error");
    REQUIRE(refusal != nullptr);
    CHECK(refusal->token == kClient + clockwork::kSettledWaits);
    const auto why = osc_test::parseReply(refusal->data.data(), static_cast<uint32_t>(refusal->data.size()));
    CHECK(why.argString(0) == "/clockwork/clock/settled/wait");

    // The rest are answered together, each to its asker, on the block the settle ends.
    std::vector<lanes_test::EgressFrame> answered;
    for (uint32_t b = 1; b < 4 * clockwork::kAnchorSettleBlocks && !settledByMetrics(lane); ++b) {
        lane.tick();
        answered = lane.drainRt();
    }
    REQUIRE(settledByMetrics(lane));
    for (int32_t id = 0; id < static_cast<int32_t>(clockwork::kSettledWaits); ++id) {
        const auto* a = settledAnswer(answered, id);
        REQUIRE(a != nullptr);
        CHECK(a->token == kClient + static_cast<uint32_t>(id));
    }
    CHECK(settledAnswer(answered, static_cast<int32_t>(clockwork::kSettledWaits)) == nullptr);
}

TEST_CASE("dsp boundary: a wait for the clock to settle whose answer has no room in the replies is kept, and "
          "answered on the first block that has room", "[boundary][lanes][clock][settled]") {
    // The answer is written only where the reply ring has room (answer_settled): into a full ring it would be
    // dropped and counted, and the asker would wait for ever. Here nothing reads the replies, the guest's pongs
    // fill the ring until one is refused, and the clock is then anchored again with an ask waiting.
    lanes_test::Lane lane;
    uint32_t blocks = 0;
    const auto first = osc_test::message("/clockwork/clock/settled/wait", 41);
    REQUIRE(lane.ingress(first.ptr(), first.size(), kClient));
    tickUntilSettled(lane, 41, blocks);

    const auto ping = osc_test::message("/dummy/ping");
    const auto refused = [&] { return metricOf(lane, offsetof(PerformanceMetrics, egress_frames_refused)); };
    const uint32_t refusedAtStart = refused();
    for (uint32_t b = 0; b < 100000 && refused() == refusedAtStart; ++b) {
        lane.ingress(ping.ptr(), ping.size(), kClient);
        lane.tick();
    }
    REQUIRE(refused() > refusedAtStart);   // the ring is full: a pong had no room

    lane.comeBack();
    const auto ask = osc_test::message("/clockwork/clock/settled/wait", 42);
    REQUIRE(lane.ingress(ask.ptr(), ask.size(), kClient));
    const uint32_t anchors = metricOf(lane, offsetof(PerformanceMetrics, clock_anchors));
    uint32_t held = 0;   // the blocks from the new anchor to its settle, the replies unread throughout
    do {
        lane.ingress(ping.ptr(), ping.size(), kClient);   // keeps the ring full through the settle
        lane.tick();
    } while (++held < 4 * clockwork::kAnchorSettleBlocks && !settledByMetrics(lane));
    REQUIRE(metricOf(lane, offsetof(PerformanceMetrics, clock_anchors)) == anchors + 1);
    REQUIRE(settledByMetrics(lane));
    CHECK(held == clockwork::kAnchorSettleBlocks);
    CHECK(settledAnswer(lane.drainRt(), 42) == nullptr);   // settled, and no room: not answered, and not dropped
    lane.tick();                                           // read, the ring has room
    const auto frames = lane.drainRt();
    const auto* answer = settledAnswer(frames, 42);
    REQUIRE(answer != nullptr);
    CHECK(answer->token == kClient);
}

TEST_CASE("dsp boundary: an address clockwork claims never reaches the DSP",
          "[boundary][lanes]") {
    // The other half of the namespace rule (docs/BOUNDARY.md §3). "/clockwork/" is
    // answered by clockwork on the audio thread; the DSP is not consulted
    // and cannot answer, so a "/clockwork/" verb that looked like a DSP verb
    // must still come back from clockwork.
    lanes_test::boot();
    lanes_test::drainRt();

    const auto ping = osc_test::message("/clockwork/ping");
    REQUIRE(lanes_test::ingress(ping.ptr(), ping.size(), kClient));

    const auto frames = lanes_test::tickUntil(4, "/clockwork/pong");
    const auto* pong  = findAddress(frames, "/clockwork/pong");
    REQUIRE(pong != nullptr);
    CHECK(pong->token == kClient);

    // And nothing under that prefix was answered by the DSP as well — one
    // claim, not two.
    CHECK(findAddress(frames, "/dummy/pong") == nullptr);
}

TEST_CASE("dsp boundary: dsp_describe answers before any instance exists",
          "[boundary]") {
    // Static by contract: a host can report what it is linked against without
    // booting audio. Clockwork reads holds_schedule from here exactly once,
    // and the whole schedule branch turns on it.
    const DspInfo* info = dsp_describe();
    REQUIRE(info != nullptr);
    REQUIRE(info->name != nullptr);
    CHECK(std::string(info->name) == "dummy");
    CHECK(info->version != nullptr);
    // The placeholder keeps no schedule, so clockwork holds timed messages
    // for it — which is what the scheduled case below relies on.
    CHECK(info->holds_schedule == 0);
    // The memory wants are static for the same reason holds_schedule is: a
    // host checks them against its memory profile before booting audio, and
    // refuses rather than spills (test_dsp_regions.cpp). The placeholder's
    // are modest so every host in this tree meets them.
    CHECK(info->memory_bytes_wanted == 512u * 1024u);
    CHECK(info->memory_bulk_bytes_wanted == 128u * 1024u);
    // Five fields, and that is the whole declaration. A guest's definitions
    // survive a rebuild through DspConfig::persistent (test_dsp_regions.cpp),
    // and the channel map says which channel is which, which a guest reads
    // rather than is told (test_channel_map.cpp), so neither needs a verb
    // declared here.
}

// Only in a build that HAS a store to wait in. The other configuration —
// CLOCKWORK_SCHEDULER=OFF, where this same DSP asks clockwork to hold and
// it cannot — is pinned by test_scheduler_absent.cpp, which asserts the
// message arrives at once with its timetag intact instead.
#if CLOCKWORK_SCHEDULER
TEST_CASE("dsp boundary: a timed message waits in clockwork and arrives on time",
          "[boundary][lanes][timing]") {
    // holds_schedule is 0, so clockwork parks a timestamped bundle and
    // releases it in the block it comes due. Observed through the pulse grid,
    // which is the one thing about the placeholder that is checkable to the
    // frame: the bundle carries a reconfigure, so "did it fire yet" is
    // answerable from the samples rather than from a log line.
    const uint32_t bl = lanes_test::boot();
    // The grid is counted from the DSP's creation, not the fixture's, and
    // other cases rebuild the DSP on this engine: start one here and count
    // from it (LanesFixture.h), or this case passes only in the orders that
    // run it before a rebuild.
    lanes_test::freshDsp();

    // Due a good many blocks out — far enough that a harness which fired it
    // immediately, or forwarded it straight to the DSP, is unmistakable.
    constexpr int kBlocksAhead = 40;
    const uint64_t now = lanes_test::tick();
    const uint64_t dueFrame = now + static_cast<uint64_t>(kBlocksAhead) * bl;

    const auto inner = osc_test::message("/dummy/pulse", 5, 100);
    const auto pkt   = osc_test::bundle(
        clockwork::Timetag::fromNtpSeconds(lanes_test::ntpAtFrame(dueFrame)).ntp(),
        { inner });
    REQUIRE(lanes_test::ingress(pkt.ptr(), pkt.size(), kClient));

    // The next block drains the bundle. It must NOT have taken effect: the
    // left channel's pulse grid is still the 24000-frame default, so a sample
    // that would be silent on the new 4800-frame grid but sounding on the old
    // one (or the other way round) still follows the old one. Rather than
    // hunting for such a frame, assert the whole block against the old grid.
    constexpr uint64_t kOldPeriod = 24000, kOldWidth = 480;   // 500 ms / 10 ms @ 48k
    constexpr uint64_t kNewPeriod = 4800,  kNewWidth = 240;   // 100 ms /  5 ms @ 48k
    const auto onOld = [](uint64_t n) { return (lanes_test::dspFrame(n) % kOldPeriod) < kOldWidth; };
    const auto onNew = [](uint64_t n) { return (lanes_test::dspFrame(n) % kNewPeriod) < kNewWidth; };
    // Left channel only: it is the positive one, and its grid is the whole
    // question here. (test_audio_path.cpp pins the channel relationship.)

    {
        const uint64_t at  = lanes_test::tick();
        const float*   out = clockwork_audio_out(lanes_test::core());
        for (uint32_t i = 0; i < bl; ++i)
            REQUIRE((out[i] != 0.0f) == onOld(at + i));
    }

    // Tick well past the due time, then check the grid moved. Deliberately not
    // pinned to one exact block: the fire window is [block start, block start +
    // one block) in OSC time, and which side of a boundary a given NTP double
    // rounds to is not the contract. That the message waited, and then arrived,
    // is.
    for (int i = 0; i < kBlocksAhead + 4; ++i) lanes_test::tick();

    {
        const uint64_t at  = lanes_test::tick();
        const float*   out = clockwork_audio_out(lanes_test::core());
        for (uint32_t i = 0; i < bl; ++i)
            REQUIRE((out[i] != 0.0f) == onNew(at + i));
    }

    // Restore the default for whatever runs next — the fixture is a process
    // singleton and this case has just moved a global.
    const auto restore = osc_test::message("/dummy/pulse", 10, 500);
    REQUIRE(lanes_test::ingress(restore.ptr(), restore.size(), 0));
    lanes_test::tick();
    lanes_test::drainRt();
    {
        const uint64_t at  = lanes_test::tick();
        const float*   out = clockwork_audio_out(lanes_test::core());
        for (uint32_t i = 0; i < bl; ++i)
            REQUIRE((out[i] != 0.0f) == onOld(at + i));
    }
}

TEST_CASE("dsp boundary: sched/flush drops what /clockwork/schedule holds, as natively",
          "[boundary][lanes][scheduler]") {
    // The flush is the store's, and the store is the same on every host, so
    // every host answers it: a client can cancel a pending note on any host.
    const uint32_t bl = lanes_test::boot();
    lanes_test::drainRt();

    constexpr int kBlocksAhead = 8;
    const auto schedulePing = [&] {
        const uint64_t due = lanes_test::position() + static_cast<uint64_t>(kBlocksAhead) * bl;
        const auto inner = osc_test::message("/dummy/ping");
        osc_test::Builder b;
        b.begin("/clockwork/schedule")
            << static_cast<osc::int64>(clockwork::Timetag::fromNtpSeconds(lanes_test::ntpAtFrame(due)).ntp())
            << osc::Blob(inner.ptr(), static_cast<osc::osc_bundle_element_size_t>(inner.size()));
        const auto pkt = b.end();
        REQUIRE(lanes_test::ingress(pkt.ptr(), pkt.size(), kClient));
    };

    // Held, then answered at its time: what the flush has to stop.
    schedulePing();
    auto frames = lanes_test::tickUntil(kBlocksAhead * 3, "/dummy/pong");
    REQUIRE(findAddress(frames, "/dummy/pong") != nullptr);

    // Held, then flushed: never answered, and the flush is not refused.
    schedulePing();
    lanes_test::tick();
    const auto flush = osc_test::message("/clockwork/sched/flush");
    REQUIRE(lanes_test::ingress(flush.ptr(), flush.size(), kClient));
    frames = lanes_test::tickUntil(kBlocksAhead * 3, "/dummy/pong");
    CHECK(findAddress(frames, "/clockwork/error") == nullptr);
    CHECK(findAddress(frames, "/dummy/pong") == nullptr);
}

TEST_CASE("dsp boundary: a /clockwork/schedule it cannot read is refused to the sender",
          "[boundary][lanes][scheduler]") {
    // Counted in the drop metric and answered: the metric says something was
    // lost, the refusal tells the client which message and why.
    lanes_test::boot();
    lanes_test::drainRt();

    const auto inner = osc_test::message("/dummy/ping");
    osc_test::Builder b;
    b.begin("/clockwork/schedule")   // an int where the time goes
        << static_cast<osc::int32>(7)
        << osc::Blob(inner.ptr(), static_cast<osc::osc_bundle_element_size_t>(inner.size()));
    const auto pkt = b.end();
    REQUIRE(lanes_test::ingress(pkt.ptr(), pkt.size(), kClient));

    const auto frames = lanes_test::tickUntil(4, "/clockwork/error");
    const auto* err = findAddress(frames, "/clockwork/error");
    REQUIRE(err != nullptr);
    CHECK(err->token == kClient);
    const auto r = osc_test::parseReply(err->data.data(), static_cast<uint32_t>(err->data.size()));
    CHECK(r.argString(0) == "/clockwork/schedule");
    CHECK(r.argString(1) == "malformed");
    CHECK(findAddress(frames, "/dummy/pong") == nullptr);

    // The count is logged as well, and the line is taken here: the lane outlives this case (takeDropLine).
    CHECK(lanes_test::takeDropLine("timed bundle").find("1 timed bundle dropped") != std::string::npos);
}
#endif // CLOCKWORK_SCHEDULER

TEST_CASE("dsp boundary: input reaches the DSP on the channel the host filled",
          "[boundary][lanes][audio]") {
    // The input half of dsp_process, which nothing else here touches.
    //
    // Clockwork owns this buffer: its own channel-major staging, never an
    // address computed inside the DSP's own signal storage, and dsp_process
    // is handed channel pointers into it. If that wiring were wrong the DSP
    // would read silence, or the wrong channel, or memory belonging to
    // something else — and nothing but this would notice.
    //
    // The placeholder's echo mode makes it observable: output channel c is
    // input channel c, verbatim, so a distinguishable value per channel says
    // exactly which input landed where.
    const uint32_t bl = lanes_test::boot();
    REQUIRE(lanes_test::kInChannels >= 2);

    const auto echo = osc_test::message("/dummy/echo");
    REQUIRE(lanes_test::ingress(echo.ptr(), echo.size(), 0));
    lanes_test::tick();          // the block that applies it
    lanes_test::drainRt();

    // A different constant per channel, and a ramp within each, so a
    // half-block copy or an off-by-one offset is visible too.
    float* in = clockwork_audio_in(lanes_test::core());
    REQUIRE(in != nullptr);
    for (uint32_t ch = 0; ch < lanes_test::kInChannels; ++ch)
        for (uint32_t i = 0; i < bl; ++i)
            in[ch * bl + i] = static_cast<float>(ch + 1) + static_cast<float>(i) / 1000.0f;

    lanes_test::tick();
    const float* out = clockwork_audio_out(lanes_test::core());
    REQUIRE(out != nullptr);
    for (uint32_t ch = 0; ch < lanes_test::kInChannels; ++ch)
        for (uint32_t i = 0; i < bl; ++i)
            REQUIRE(out[ch * bl + i] ==
                    static_cast<float>(ch + 1) + static_cast<float>(i) / 1000.0f);

    // Put the placeholder back for whatever runs next.
    const auto restore = osc_test::message("/dummy/pulse", 10, 500);
    REQUIRE(lanes_test::ingress(restore.ptr(), restore.size(), 0));
    lanes_test::tick();
    lanes_test::drainRt();
}

// ── Channel counts move while running ────────────────────────────────────────
//
// Ableton Link peers join and leave, aux sinks come and go, a device switch
// brings a different interface. So the counts arrive per block rather than in
// the config, and a channel index is a STABLE SLOT: a stream ending must not
// renumber the streams after it, because renumbering silently hands the DSP
// somebody else's audio on a channel it is already processing.
//
// Driven straight against the DSP rather than through clockwork: the
// contract under test is dsp_api.h's, and going direct means the assertions
// are about the boundary and not about a device backend.

namespace {

struct DirectDsp {
    DspConfig cfg{};
    struct Dsp* dsp = nullptr;

    DirectDsp(uint32_t max_in, uint32_t max_out) {
        cfg.sample_rate = 48000.0;
        cfg.block_size = 64;
        cfg.max_input_channels = max_in;
        cfg.max_output_channels = max_out;
        char err[DSP_REFUSAL_BYTES] = {};
        dsp = dsp_new(&cfg, nullptr, err, sizeof err);
        INFO(err);
        REQUIRE(dsp != nullptr);
    }
    ~DirectDsp() { dsp_free(dsp); }
};

} // namespace

TEST_CASE("dsp boundary: a refusal is written into the host's buffer, cut short to fit",
          "[dsp][boundary]") {
    DspConfig cfg{};   // no rate and no block: refused
    char err[DSP_REFUSAL_BYTES];
    std::memset(err, 'x', sizeof err);
    REQUIRE(dsp_new(&cfg, nullptr, err, sizeof err) == nullptr);
    CHECK(std::string(err).find("dummy dsp") == 0);

    // Eight bytes hold seven characters and the NUL, and nothing is written past them.
    char small[12];
    std::memset(small, 'x', sizeof small);
    REQUIRE(dsp_new(&cfg, nullptr, small, 8) == nullptr);
    CHECK(std::string(small, 7) == "dummy d");
    CHECK(small[7] == '\0');
    CHECK(small[8] == 'x');
}

TEST_CASE("dsp boundary: channel counts are per block, and slots are stable",
          "[dsp][channels]") {
    constexpr uint32_t kFrames = 64;
    constexpr uint32_t kMax = 4;
    DirectDsp d(kMax, kMax);

    // Distinguishable input per slot: slot c carries the constant c + 1.
    std::vector<std::vector<float>> in_store(kMax, std::vector<float>(kFrames, 0.0f));
    std::vector<std::vector<float>> out_store(kMax, std::vector<float>(kFrames, -99.0f));
    const float* in_ptrs[kMax];
    float* out_ptrs[kMax];
    for (uint32_t c = 0; c < kMax; ++c) {
        for (uint32_t i = 0; i < kFrames; ++i) in_store[c][i] = static_cast<float>(c + 1);
        in_ptrs[c] = in_store[c].data();
        out_ptrs[c] = out_store[c].data();
    }

    // Echo mode, so what comes out names the input slot it came from.
    const auto echo = osc_test::message("/dummy/echo");
    // Immediately, token 0, no block time — the same block time the
    // dsp_process calls below render at.
    dsp_osc(d.dsp, echo.ptr(), echo.size(), clockwork_timetag_immediately(), 0, ClockworkTimetag{});

    SECTION("a slot keeps its identity when the count shrinks") {
        dsp_process(d.dsp, in_ptrs, 4, out_ptrs, 4, kFrames, ClockworkTimetag{});
        for (uint32_t c = 0; c < 4; ++c) {
            REQUIRE(out_store[c][0] == Approx(static_cast<float>(c + 1)));
        }

        // Two streams end. The survivors must NOT be renumbered: slot 0 is
        // still input 0, not whatever slid down into it.
        for (auto& o : out_store) std::fill(o.begin(), o.end(), -99.0f);
        dsp_process(d.dsp, in_ptrs, 2, out_ptrs, 2, kFrames, ClockworkTimetag{});
        REQUIRE(out_store[0][0] == Approx(1.0f));
        REQUIRE(out_store[1][0] == Approx(2.0f));

        // And nothing was written above the live count.
        REQUIRE(out_store[2][0] == Approx(-99.0f));
        REQUIRE(out_store[3][0] == Approx(-99.0f));
    }

    SECTION("growing back is not a rebuild") {
        dsp_process(d.dsp, in_ptrs, 1, out_ptrs, 1, kFrames, ClockworkTimetag{});
        REQUIRE(out_store[0][0] == Approx(1.0f));

        // A peer arrives mid-session. No dsp_new, no dropout: the next block
        // simply carries more channels.
        dsp_process(d.dsp, in_ptrs, 4, out_ptrs, 4, kFrames, ClockworkTimetag{});
        for (uint32_t c = 0; c < 4; ++c) {
            REQUIRE(out_store[c][0] == Approx(static_cast<float>(c + 1)));
        }
    }

    SECTION("an output with no matching input is silent, not stale") {
        // Three outputs, one input: the two unmatched outputs must be written
        // silent rather than left holding whatever was in the buffer.
        dsp_process(d.dsp, in_ptrs, 1, out_ptrs, 3, kFrames, ClockworkTimetag{});
        REQUIRE(out_store[0][0] == Approx(1.0f));
        REQUIRE(out_store[1][0] == Approx(0.0f));
        REQUIRE(out_store[2][0] == Approx(0.0f));
    }

    SECTION("no input at all is silence, not a crash") {
        dsp_process(d.dsp, nullptr, 0, out_ptrs, 2, kFrames, ClockworkTimetag{});
        REQUIRE(out_store[0][0] == Approx(0.0f));
        REQUIRE(out_store[1][0] == Approx(0.0f));
    }
}

// ── DspHost::log — the third door out ───────────────────────────────────────

TEST_CASE("dsp boundary: what the DSP logs leaves as an addressed OSC message",
          "[boundary][lanes]") {
    lanes_test::boot();
    lanes_test::drainRt();

    // The three ways out of a DSP are not interchangeable and this is the one
    // with no addressee at all. emit_osc answers an token; send_sink names an
    // endpoint; log has neither, so clockwork has to give it one — it frames
    // the line as /clockwork/debug and puts it on the same egress ring as
    // everything else, which is what lets a host dispatch it to a console
    // without a second transport existing for diagnostics.
    const auto say = osc_test::message("/dummy/log", "boundary log probe");
    REQUIRE(lanes_test::ingress(say.ptr(), say.size(), kClient));

    const auto frames = lanes_test::tickUntil(4, "/clockwork/debug");
    const auto* line  = findAddress(frames, "/clockwork/debug");
    REQUIRE(line != nullptr);

    // The text arrived intact, as a string argument. Asserting the CONTENT and
    // not merely that something showed up: the ring carries clockwork's own
    // boot chatter too, and "a /clockwork/debug frame exists" would pass against
    // a log callback that dropped every line a DSP gave it.
    const auto r = osc_test::parseReply(line->data.data(),
                                        static_cast<uint32_t>(line->data.size()));
    REQUIRE(r.argString(0) == "boundary log probe");
}

// ── The guest's window has a name once the guest binds ────────────────────
// The arena table's window entry carries what dsp_describe() declares
// (DspInfo::window_magic, window_version), written at bind, so a client that
// reads the window by hand knows which guest and which layout it is looking
// at before it casts a pointer. The dummy guest declares 'DUMY', layout 1.
TEST_CASE("dsp boundary: the table names the guest's window once the guest binds",
          "[dsp][arena][audience]") {
    lanes_test::boot();
    const ClockworkArenaHeader* h = clockwork_arena_header(lanes_test::core());
    REQUIRE(h != nullptr);
    const ClockworkArenaEntry* w = clockwork_arena_find(h, CLOCKWORK_ARENA_GUEST_WINDOW);
    REQUIRE(w != nullptr);
    const DspInfo* info = dsp_describe();
    REQUIRE(info != nullptr);
    CHECK(info->window_magic == 0x44554D59u);
    CHECK(w->geom[CLOCKWORK_GEOM_WINDOW_MAGIC]   == info->window_magic);
    CHECK(w->geom[CLOCKWORK_GEOM_WINDOW_VERSION] == info->window_version);
    // And it is a public region, in the guest-public area.
    CHECK(clockwork_arena_public(h, CLOCKWORK_ARENA_GUEST_WINDOW));
    CHECK(clockwork_arena_area_of(h, w) == CLOCKWORK_AREA_GUEST_PUBLIC);
}
