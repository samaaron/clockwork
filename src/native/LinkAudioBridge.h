// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron
/*
 * LinkAudioBridge.h — the audio side of Ableton Link.
 *
 * Owns the publish-side main sink and the user-added aux sinks, and the
 * receive-side per-channel input subscriptions. Clock sync (tempo, transport,
 * peers) is NOT here — that stays in ClockworkClock's LinkSession, whose
 * ableton::LinkAudio instance the bridge borrows by reference. LinkAudioHost
 * owns the bridge and is what the engine talks to.
 *
 * PEER AUDIO ARRIVES AS ORDINARY INPUT CHANNELS. Each subscription owns a
 * source port (clockwork_ports.h) attached to a channel pair (clockwork_port_bus.h); a
 * worker thread renders the peer's stream into it with clockwork_port_produce, and
 * pull_port_sources reads it into the DSP's input channels just before
 * dsp_process. That is the same route a WAV file takes, and clockwork_ports.h names
 * both cases in its own list of the plumbings it exists to replace. Nothing
 * here reaches into the guest's storage, so peer audio needs no guest.
 *
 * PRODUCING AHEAD IS SAFE BECAUSE THE RENDERER WORKS IN BEATS. It converts a
 * host time to a beat range through the session state and reads the peer's
 * buffers, which carry beat ranges of their own. A tempo change moves
 * time-per-beat for everyone at once, so audio already queued stays where it
 * belongs on the timeline; there is no future timestamp to guess and nothing
 * to invalidate. See kLatencyInBeats in vendor/LinkAudioInputRenderer.hpp.
 *
 * Two compile shapes selected by CLOCKWORK_LINK_AUDIO:
 *   1 — the real bridge (this header declares; LinkAudioBridge.cpp defines).
 *   0 — an inline no-op bridge: every method returns empty/false, so a build
 *       without Link still constructs a LinkAudioHost. No separate TU.
 */
#pragma once

#include "native/RealtimeThread.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// The shapes the bridge answers in. Defined once here — both compile shapes
// below produce them — and re-exported by LinkAudioHost, which is the name
// callers use.
namespace link_audio {

struct Channel {
    std::string channelId;
    std::string channelName;
    std::string peerId;
    std::string peerName;
};

enum class ConnectionState { NotSubscribed = 0, Connecting = 1, Connected = 2, Dropout = 3 };

struct InputStatus {
    std::string     peerName;
    std::string     channelName;
    uint32_t        busIdx{0};
    uint32_t        sampleRate{0};
    // Source's actual channel count (1 or 2). 0 until the first buffer
    // arrives. A subscription always claims 2 input channels regardless.
    uint32_t        sourceNumChannels{0};
    float           bufferedSeconds{0.0f};
    ConnectionState state{ConnectionState::NotSubscribed};
    uint64_t        droppedSourceBuffers{0};   // our queue saturated
    uint64_t        networkGapBuffers{0};      // upstream loss (Info::count gaps)
    uint64_t        totalSourceBufferCalls{0}; // diagnostic: raw onSourceBuffer invocations
    uint64_t        duplicateCountCalls{0};    // diagnostic: invocations with repeated count
    double          latencySeconds{0.0};       // current playback lookahead
    // What reached the audio thread, which the counters above cannot see: a
    // stream can arrive whole and still be heard broken.
    uint64_t        underruns{0};   // frames the audio thread found missing, since audio began
    uint64_t        resyncs{0};     // times the stream's place was lost and found again
    uint64_t        warps{0};       // renders that left the read position a frame or more off
    int32_t         driftPpm{0};    // the read rate against the rates' ratio, lately
};

// Every input taken together, as the metrics carry it.
struct InputHealth {
    uint32_t inChannels{0};
    uint32_t streamRate{0};
    int32_t  driftPpm{0};
    uint32_t bufferedMs{0};
    // Every input's underruns (InputStatus::underruns), those of inputs since
    // removed included: a count that only goes up.
    uint64_t underruns{0};
};

struct SinkInfo {
    std::string name;
    uint32_t    busIdx{0};
    uint32_t    numChannels{0};
    bool        hasSubscriber{false};
};

/*
 * Does a stereo peer stream starting at `busIdx` fit an engine `inChannels`
 * wide? Both busIdx and busIdx+1 have to be inside the width.
 *
 * `inChannels` is the width the DSP ALLOCATED — device inputs plus the lanes
 * reserved above them (clockwork_reserve_lanes) — not the device's own width.
 * A client subscribes into a reserved lane, which always sits above the
 * device's channels, so validating against the device refuses everything.
 *
 * Written as a subtraction rather than `busIdx + 1 >= inChannels` so a busIdx
 * of UINT32_MAX cannot wrap the addition into a pass.
 */
inline bool channelPairFits(uint32_t busIdx, uint32_t inChannels) {
    return busIdx < inChannels && (inChannels - busIdx) >= 2;
}

/*
 * The pair a new subscription gets: the first of the Link Audio lanes
 * (`lanes` channels from `base`, clockwork_link_audio_lane_base) that no
 * subscription in `held` starts on. Nothing when every pair is held; an odd
 * lane at the top is never half of one.
 */
inline std::optional<uint32_t> firstFreePair(uint32_t base, uint32_t lanes,
                                             const std::vector<uint32_t>& held) {
    for (uint32_t offset = 0; offset + 2 <= lanes; offset += 2) {
        const uint32_t pair = base + offset;
        if (std::find(held.begin(), held.end(), pair) == held.end()) return pair;
    }
    return std::nullopt;
}

// Per-subscription lookahead cap: the renderer's ring capacity.
constexpr double kMaxInputLatencySeconds = 2.0;

// Why a subscription was refused, where its channel would be in
// /clockwork/clock/audio/input/add.reply. All below zero, as the one refusal
// there used to be (-1), so a client that reads only "below zero" is as it
// was; one that reads which can tell its user without asking what there is.
constexpr int32_t kRefused           = -1;   // any other reason: it is in the log
constexpr int32_t kRefusedNoPeer     = -2;   // no peer of that name publishes anything
constexpr int32_t kRefusedNoChannel  = -3;   // the peer is there and does not publish that
constexpr int32_t kRefusedNoPairFree = -4;   // every pair of the Link Audio lanes is in use

} // namespace link_audio

// CLOCKWORK_LINK_AUDIO selects the audio half of Link: peer audio in, and a publish
// out. An explicit choice — the CLOCKWORK_LINK_AUDIO option in CMakeLists.txt, which
// defines CLOCKWORK_WITH_LINK_AUDIO — not one implied by anything else.
//
// IT DOES NOT DEPEND ON A GUEST. Link audio is clockwork moving frames
// between an endpoint and its channels, which is the same job whether the
// guest is scsynth, the dummy, or absent, so no guest option gates it.
//
// It is separate from CLOCKWORK_LINK because it pulls in the GPL renderer
// and a network endpoint, neither of which tempo sync needs. TEMPO, TRANSPORT
// AND PEERS DO NOT COME THROUGH HERE — they are the clock's LinkSession.
#if defined(CLOCKWORK_LINK) && defined(CLOCKWORK_WITH_LINK_AUDIO)
#define CLOCKWORK_LINK_AUDIO 1
#else
#define CLOCKWORK_LINK_AUDIO 0
#endif

struct ClockworkCore;   // clockwork_core.h

#if CLOCKWORK_LINK_AUDIO

#include "native/vendor/LinkAudioInputRenderer.hpp"
#include "clockwork_port_bus.h"
#include "clockwork_ports.h"
#include "native/EndpointRequests.h"
#include "workers/wait_word.h"

#include <ableton/LinkAudio.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <stop_token>

class LinkAudioBridge {
public:
    // Both out of line: the stand-in channels' type is the .cpp's alone.
    explicit LinkAudioBridge(ableton::LinkAudio& link);
    /*
     * Stop the worker, then give the ports back.
     *
     * The worker is joined FIRST so nothing is rendering into a port while it
     * is being closed. Then the subscriptions go, which is what returns their
     * slots: the registry holds 64 and reclaims them only on close, so a
     * bridge that drops its subscriptions without closing them leaks one slot
     * per subscription per engine, and a process that builds an engine per
     * test eventually cannot open a port at all.
     */
    ~LinkAudioBridge();

    LinkAudioBridge(const LinkAudioBridge&) = delete;
    LinkAudioBridge& operator=(const LinkAudioBridge&) = delete;

    // ─── Publish gate + channel discovery ────────────────────────────────
    // setPublishEnabled reflects immediately when linkEnabled (creates/destroys
    // the main sink + clears aux sinks); otherwise the next ensureMainSink (on
    // the next non-Off visibility transition) creates the sink.
    void setPublishEnabled(bool publish, bool linkEnabled);
    bool isPublishEnabled() const { return mAudioPublishEnabled; }
    std::vector<link_audio::Channel> listChannels() const;

    // The lanes subscriptions arrive on (clockwork_reserve_link_audio_lanes),
    // reserved on the engine's core before the boot that lays them out: eight
    // stereo peers at once.
    static constexpr uint32_t kLanes = 16;
    static void reserveLanes(ClockworkCore* core);

    // ─── Input subscriptions ──────────────────────────────────────────────
    // The peer's channel onto a pair of the Link Audio lanes, which the bridge
    // chooses; the pair it chose, or nothing if refused (logged). Adding the
    // same (peer, channel) again keeps its pair.
    // `refused`, when given, is why not: one of link_audio::kRefused*.
    std::optional<uint32_t> addInput(const char* peerName, const char* channelName,
                                     int32_t* refused = nullptr);
    void removeInput(const char* peerName, const char* channelName);
    void clearInputs();
    bool setInputLatencySeconds(const char* peerName, const char* channelName,
                                double seconds);
    // One latency for every subscription: those there now, and each added
    // after, until it is given its own. False, and nothing changed, outside
    // [0, kMaxInputLatencySeconds].
    bool setInputsLatencySeconds(double seconds);
    std::vector<link_audio::InputStatus> listInputs() const;

    // ─── Auxiliary sinks ──────────────────────────────────────────────────
    bool addSink(const char* name, uint32_t busIdx, uint32_t numChannels);
    void removeSink(const char* name);
    std::vector<link_audio::SinkInfo> listSinks() const;

    // ─── Endpoint: peer audio into a source port ──────────────────────────
    //
    // There is no RT-thread drain. Each subscription owns a source
    // port attached to its channel pair (clockwork_port_bus.h), a worker thread
    // fills it with clockwork_port_produce, and pull_port_sources reads it into the
    // DSP's input channels just before dsp_process — the same route disk
    // streaming takes. The audio thread is not involved in getting peer audio
    // here at all, and nothing reaches into the guest's storage.
    //
    // The rate is the endpoint's one dependency on the audio path: the
    // renderer resamples the peer's stream onto our timeline and needs to know
    // what "a frame" is. Set it before subscriptions arrive; the worker idles
    // until it has both a rate and something to fill.
    // `allocatedInputChannels` is the width the DSP allocated (device inputs
    // plus reserved lanes), NOT the device's width — see channelPairFits.
    // Where the lanes are is `core`'s, as its last build laid them out.
    void setAudioFormat(ClockworkCore* core, uint32_t sampleRate, uint32_t allocatedInputChannels);

    // Once per block, after it has read its ports: where each subscription's
    // port stands, and the host time the next block reads it at — the date
    // of every frame the endpoint writes from there. Wakes the endpoint when it
    // asked for a block or for room. Audio thread only: no locks, no
    // allocation.
    void dateReads(uint64_t nextReadHostMicros);

    void publishAuxSinks(const float* busPool, uint32_t blockSize, uint32_t numBuses,
                         uint32_t sampleRate, uint64_t hostMicrosForBufferBegin,
                         double quantum);
    bool publishAudioBlock(const float* leftChannel, const float* rightChannel,
                           size_t numFrames, uint32_t sampleRate,
                           uint64_t hostMicrosForBufferBegin, double quantum);

    // ─── Visibility-change support (LinkAudioHost, on the clock's visibility protocol) ─
    // Clear all subs / aux sinks / the main sink — they bind to the current
    // Link substrate's session-scoped channelIds, so they must drop before the
    // Link gateway tears down and be re-added after the next non-Off transition.
    void resetForVisibilityChange();
    // Recreate the main sink if publishing is enabled (called after Link comes
    // back up). No-op when publish is off.
    void ensureMainSink();

    // ─── Metrics (read by LinkAudioHost::publishMetrics) ─────────────────
    // RT-safe try_lock reads of the aux-sink count and aggregated input health.
    // Each returns false (writing nothing) when the lock is contended.
    bool tryReadSinkCount(uint32_t& outCount) const;
    bool tryReadInputHealth(link_audio::InputHealth& out) const;

    // Whether the endpoint worker runs as a real-time thread: what the OS
    // answered when the worker asked, once it has (nothing while it hasn't,
    // or isn't running). It feeds the audio thread, so it is scheduled as
    // one; the engine can only ask, and a refusal is reported here and in
    // the log rather than hidden.
    std::optional<clockwork::RealtimeStatus> endpointRealtime() const {
        const int status = mEndpointRealtime.load(std::memory_order_acquire);
        if (status < 0) return std::nullopt;
        return static_cast<clockwork::RealtimeStatus>(status);
    }

    // Blocks that have dated their reads (dateReads with a Link clock), by
    // whichever driver rendered them. Every driver must: a driver that does
    // not leaves the endpoint waiting for a date that never comes, and a
    // peer's audio dropped at the door. Subscriptions or none.
    uint64_t datedBlocks() const { return mDatedBlocks.load(std::memory_order_relaxed); }

    // ─── A stand-in peer ──────────────────────────────────────────────────
    //
    // A peer the engine hears without Link's network, for tests that must
    // hear the same thing on every run. Its channels are listed with Link's
    // (listChannels) and subscribed the same way (addInput). Its audio is cut
    // into Link's wire chunks and stamped on the session by Link's own
    // Resizer, as a Link peer's sink does, and each chunk is handed to the
    // subscriptions as Link's source hands it, so everything after Link's
    // network is what a real peer's audio meets. With Link off the session is
    // the engine's own, and nothing else can join it.
    void addStandInChannel(const char* peerName, const char* channelName);
    // The peer's audio: `numFrames` frames of `numChannels` (1 or 2),
    // interleaved, at `sampleRate`, the first heard at `hostMicros` on Link's
    // clock. Like a Link peer's, it goes nowhere while nothing subscribes.
    // False when there is no such stand-in channel or the audio is malformed.
    bool sendStandInAudio(const char* peerName, const char* channelName, const float* interleaved,
                          uint32_t numFrames, uint32_t numChannels, uint32_t sampleRate,
                          uint64_t hostMicros);

    // ─── The endpoint, run by hand ────────────────────────────────────────
    //
    // By hand, the endpoint has no thread of its own and runs when
    // runEndpoint() is called: every pass there is work for, as a worker that
    // is never late runs. For tests that must hear the same thing on every
    // run, which make it late by not calling.
    void setEndpointByHand(bool byHand);
    void runEndpoint();

    // When the next block reads, on Link's clock, as the last block dated it
    // (dateReads); 0 before any block has.
    uint64_t nextReadMicros() const { return mNextReadMicros.load(std::memory_order_relaxed); }

private:
    // Up to 2048-frame stereo blocks; the DSP normally runs at 128.
    static constexpr size_t kSinkMaxSamples = 4096;

    // Audio-channel name for the main sink (Live displays one row per channel
    // under each peer). "Main" matches Live's convention for its primary output.
    std::string mChannelNameCache{"Main"};

    ableton::LinkAudio& mLink;

    std::optional<ableton::LinkAudioSink> mSink;
    // Serialises sink reset/emplace against the audio thread's publishAudioBlock
    // dereference (audio thread uses try_lock).
    mutable std::mutex mSinkMutex;

    // Audio-publish gate. False = don't create the main sink even if the Link
    // mesh is up. App must explicitly setPublishEnabled(true).
    bool mAudioPublishEnabled{false};

    // One subscription per Link channel. Multiple are active concurrently;
    // (peerName, channelName) is the replacement key. Each owns one channel
    // pair, and one source port bound to it.
    struct InputSubscription {
        std::unique_ptr<clockwork_link::LinkAudioInputRenderer<ableton::LinkAudio>> renderer;
        uint32_t    busIdx{0};
        std::string peerName;
        std::string channelName;
        // The port this subscription's audio arrives through, and the slot the
        // bus binding is keyed on. CLOCKWORK_PORT_NONE until openPortFor succeeds;
        // a subscription without one is inert rather than an error, because a
        // full port registry is a resource limit and not a bad request.
        ClockworkPort port{CLOCKWORK_PORT_NONE};
        // Distinguishes a re-arm of the same channel from a peer rejoin that
        // publishes a new id. Same-id replacements reuse the existing renderer
        // so diagnostic counters survive.
        ableton::ChannelId channelId{};
        // The port counts every frame the audio thread found missing, the
        // wait before the first audio included. A gap is one after the stream
        // began, so its count starts at the worker's first offer.
        std::optional<uint64_t> underrunsAtStart;
        // Underruns, resyncs and warps as the worker last saw them, and when
        // that last went up, on Link's clock as the reads are dated: a stream
        // in trouble lately reads as a dropout.
        uint64_t troubleSeen{0};
        uint64_t troubleAtMicros{0};
        // Fed by a stand-in peer, not a Link source.
        bool     standIn{false};
    };
    uint64_t underrunsSinceStart(const InputSubscription& sub) const;
    uint64_t troubleOf(const InputSubscription& sub) const;
    float bufferedSecondsOf(const InputSubscription& sub) const;
    // A subscription's end, however it comes (removed, cleared, replaced,
    // dropped by a lane move or a visibility change, refused as it was added):
    // its underruns stay counted in mRetiredUnderruns, and its port is
    // detached and closed, since the port registry is the process's and
    // outlives the engine. Call with mInputSubMutex held.
    void endInput(InputSubscription& sub);
    std::vector<InputSubscription> mInputSubs;
    // What a new subscription starts at (setInputsLatencySeconds); the
    // renderer's own until one is set. Under mInputSubMutex.
    std::optional<double> mInputsLatency;
    // The stand-in peer's channels (LinkAudioBridge.cpp). Under mInputSubMutex.
    struct StandInChannel;
    std::vector<std::unique_ptr<StandInChannel>> mStandIns;
    const StandInChannel* standInNamed(const char* peerName, const char* channelName) const;
    // The underruns of subscriptions since removed. Under mInputSubMutex.
    uint64_t mRetiredUnderruns{0};
    // Lock-free fast path for the empty case.
    std::atomic<size_t> mInputSubCount{0};
    // Serialises mInputSubs mutation against the endpoint worker and the
    // app-thread listInputs. No audio thread takes this.
    mutable std::mutex mInputSubMutex;

    // ─── The endpoint ─────────────────────────────────────────────────────
    //
    // One worker for every subscription: it asks each port how much room there
    // is, renders that much, and offers it. The audio thread never waits on
    // this — if the worker is late the ring drains, the audio thread reads
    // silence, and the port's own underrun counter says by how much.
    //
    // Between passes the worker blocks on mEndpointWake (run_worker). The next
    // peer buffer bumps it when the worker asked for one (askArrival), and so
    // do a subscription or rate change and the stop. For what only the audio
    // thread can tell it (a full port now has room for a chunk, or a block has
    // dated its reads) the worker asks through mEndpointRequests, and
    // dateReads wakes it at the block that answers.
    void startEndpoint();
    void stopEndpoint();
    void endpointLoop(const std::stop_token& stop);
    clockwork::NextPass endpointPass();
    ClockworkWaitWord           mEndpointWake;
    clockwork::EndpointRequests mEndpointRequests;   // a pair of lanes per bit

    // ─── When each port is read ───────────────────────────────────────────
    //
    // The renderer places what it writes at the host time those frames will
    // be read, and successive writes must follow on in time exactly as they
    // do in the port, or each one bends the audio to fit: it reads faster to
    // catch up, or loses its place and goes silent until it finds it again.
    // The clock cannot say when, read at the moment the endpoint writes: the
    // audio thread takes a whole device buffer at once and then nothing, so
    // "now plus what is queued" swings by up to a buffer from one write to the
    // next. The audio thread knows, so it says: after each block has read,
    // each port's read position and the time the next block reads from it.
    // A frame n past that position is read n frames after that time — a
    // block that found its port short read silence for the rest and left the
    // position where it was, which is why the date is taken after the read:
    // taken before, the frames written next would be placed a block early.
    // One date per pair of lanes, since the audio thread cannot take the
    // subscription lock and the pairs are fixed. A port number can come round
    // again, so a date holds for the generation of the pair it was taken in,
    // not the number.
    struct ReadDate {
        std::atomic<ClockworkPort> port{CLOCKWORK_PORT_NONE};  // set under mInputSubMutex
        std::atomic<uint32_t>      generation{0};              // up each time `port` changes
        std::atomic<uint32_t>      seq{0};                     // odd while the date is written
        std::atomic<uint32_t>      datedGeneration{0};
        std::atomic<uint64_t>      hostMicros{0};
        std::atomic<uint32_t>      readPosition{0};
    };
    std::array<ReadDate, kLanes / 2> mReadDates;
    static_assert(kLanes / 2 <= 32, "EndpointRequests has a bit per pair of lanes");
    void dateReadsOf(uint32_t busIdx, ClockworkPort port);
    void forgetReadDates(ClockworkPort port);
    // When the next frame written to `sub`'s port will be read; nothing until
    // the audio thread has dated a read of it.
    std::optional<std::chrono::microseconds> nextWriteReadAt(const InputSubscription& sub,
                                                             uint32_t sampleRate) const;
    void moveToLanes(uint32_t base, uint32_t lanes);

    // Opened per subscription; closed when it goes. Depth is scheduling slack
    // for THIS worker, not the renderer's musical latency — that is in beats
    // and lives inside the renderer.
    static constexpr uint32_t kInputPortCapacityFrames = 8192;   // ~170ms @48k
    // Rendered per pass. Bounded so one subscription cannot hold the lock for
    // an unbounded stretch while others wait.
    static constexpr uint32_t kEndpointChunkFrames = 512;

    std::jthread            mEndpointThread;
    std::atomic<bool>       mEndpointRun{false};
    std::atomic<bool>       mEndpointByHand{false};
    std::atomic<uint64_t>   mNextReadMicros{0};   // dateReads: when the next block reads
    std::atomic<int>        mEndpointRealtime{-1};   // RealtimeStatus, -1 until the worker asked
    std::atomic<uint64_t>   mDatedBlocks{0};
    std::atomic<uint32_t>   mSampleRate{0};
    // The engine's input channel count: the ceiling a subscription's
    // channel pair has to fit under. Streams come and go, so this is
    // checked per add rather than assumed once.
    std::atomic<uint32_t>   mInputChannels{0};
    // The core whose channels the subscriptions' ports are bound to, as the
    // last setAudioFormat named it.
    std::atomic<ClockworkCore*> mCore{nullptr};
    ClockworkCore* core() const { return mCore.load(std::memory_order_acquire); }
    // That core's ports, which the subscriptions' ports are opened in.
    const ClockworkPorts* ports() const { return clockwork_core_ports(core()); }
    // The Link Audio lanes (clockwork_link_audio_lane_base) as of the last
    // setAudioFormat: the pairs addInput hands out, and what every
    // subscription moves with when a wider device moves them. Under
    // mInputSubMutex.
    uint32_t                mLaneBase{0};
    uint32_t                mLanes{0};

    // Worker-owned scratch: two planar doubles for the renderer, one
    // interleaved float for the port.
    double mScratchL[kEndpointChunkFrames]{};
    double mScratchR[kEndpointChunkFrames]{};
    float  mScratchInterleaved[kEndpointChunkFrames * 2]{};

    // Auxiliary sinks bound to user-chosen bus ranges. Mutex covers the vector
    // and the per-entry hasSubscriber flag; audio thread uses try_lock and
    // skips the block on contention.
    struct ActiveSink {
        std::string            name;
        uint32_t               busIdx;
        uint32_t               numChannels;
        ableton::LinkAudioSink sink;
        bool                   hasSubscriber{false};
    };
    mutable std::mutex      mAuxSinksMutex;
    std::vector<ActiveSink> mAuxSinks;
    // Lock-free fast path for the empty case.
    std::atomic<size_t>     mAuxSinkCount{0};
};

#else  // !CLOCKWORK_LINK_AUDIO

// No-op bridge: a build without Link Audio constructs this and every Link
// Audio call inertly returns empty/false. Header-only — no separate TU. The
// publish-gate flag is tracked so LinkAudioHost keeps its SAB-parity
// behaviour, but no sink/renderer machinery exists.
class LinkAudioBridge {
public:
    LinkAudioBridge() = default;

    LinkAudioBridge(const LinkAudioBridge&) = delete;
    LinkAudioBridge& operator=(const LinkAudioBridge&) = delete;
    ~LinkAudioBridge() = default;

    void setPublishEnabled(bool publish, bool) { mAudioPublishEnabled = publish; }
    bool isPublishEnabled() const { return mAudioPublishEnabled; }
    std::vector<link_audio::Channel> listChannels() const { return {}; }

    static void reserveLanes(ClockworkCore*) {}
    std::optional<uint32_t> addInput(const char*, const char*, int32_t* refused = nullptr) {
        if (refused) *refused = link_audio::kRefused;
        return std::nullopt;
    }
    void removeInput(const char*, const char*) {}
    void clearInputs() {}
    bool setInputLatencySeconds(const char*, const char*, double) { return false; }
    bool setInputsLatencySeconds(double) { return false; }
    std::vector<link_audio::InputStatus> listInputs() const { return {}; }

    bool addSink(const char*, uint32_t, uint32_t) { return false; }
    void removeSink(const char*) {}
    std::vector<link_audio::SinkInfo> listSinks() const { return {}; }

    void setAudioFormat(ClockworkCore*, uint32_t, uint32_t) {}
    void dateReads(uint64_t) {}
    void publishAuxSinks(const float*, uint32_t, uint32_t, uint32_t, uint64_t, double) {}
    bool publishAudioBlock(const float*, const float*, size_t, uint32_t, uint64_t,
                           double) { return false; }

    void resetForVisibilityChange() {}
    void ensureMainSink() {}

    void addStandInChannel(const char*, const char*) {}
    bool sendStandInAudio(const char*, const char*, const float*, uint32_t, uint32_t, uint32_t,
                          uint64_t) { return false; }
    void setEndpointByHand(bool) {}
    void runEndpoint() {}
    uint64_t nextReadMicros() const { return 0; }

    bool tryReadSinkCount(uint32_t&) const { return false; }
    std::optional<clockwork::RealtimeStatus> endpointRealtime() const { return std::nullopt; }
    uint64_t datedBlocks() const { return 0; }
    bool tryReadInputHealth(link_audio::InputHealth&) const { return false; }

private:
    bool mAudioPublishEnabled{false};
};

#endif  // CLOCKWORK_LINK_AUDIO
