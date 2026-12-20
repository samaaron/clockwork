// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
#include "native/LinkAudioHost.h"

#include "clock/LinkSession.h"
#include "shared_memory.h"

#include <algorithm>
#include <cstdint>

#if CLOCKWORK_LINK_AUDIO
LinkAudioHost::LinkAudioHost(ClockworkClock& clock)
    : mClock(clock), mBridge(clock.linkSession().linkAudio()) {
    mClock.setLinkVisibilityListener(this);
}
#else
LinkAudioHost::LinkAudioHost(ClockworkClock& clock) : mClock(clock) {
    mClock.setLinkVisibilityListener(this);
}
#endif

LinkAudioHost::~LinkAudioHost() {
    mClock.setLinkVisibilityListener(nullptr);
}

// ─── Publish gate ───────────────────────────────────────────────────────────

void LinkAudioHost::setPublishEnabled(bool publish) {
    // The flag lives in the clock state for cross-build layout parity; the
    // sink machinery reflects immediately when the mesh is up, else the next
    // linkDidEnable creates it.
    mClock.state()->setFlag(SC_FLAG_LINK_AUDIO_PUBLISH, publish);
    mBridge.setPublishEnabled(publish, mClock.isLinkEnabled());
}

bool LinkAudioHost::isPublishEnabled() const {
    return mBridge.isPublishEnabled();
}

// ─── Channels, inputs, sinks (thin: the bridge owns them) ──────────────────

std::vector<LinkAudioHost::Channel> LinkAudioHost::listChannels() const {
    return mBridge.listChannels();
}

std::optional<uint32_t> LinkAudioHost::addInput(const char* peerName, const char* channelName,
                                                int32_t* refused) {
    return mBridge.addInput(peerName, channelName, refused);
}

void LinkAudioHost::removeInput(const char* peerName, const char* channelName) {
    mBridge.removeInput(peerName, channelName);
}

void LinkAudioHost::clearInputs() {
    mBridge.clearInputs();
}

bool LinkAudioHost::setInputLatencySeconds(const char* peerName, const char* channelName,
                                           double seconds) {
    return mBridge.setInputLatencySeconds(peerName, channelName, seconds);
}

bool LinkAudioHost::setInputsLatencySeconds(double seconds) {
    return mBridge.setInputsLatencySeconds(seconds);
}

std::vector<LinkAudioHost::InputStatus> LinkAudioHost::listInputs() const {
    return mBridge.listInputs();
}

bool LinkAudioHost::addSink(const char* name, uint32_t busIdx, uint32_t numChannels) {
    return mBridge.addSink(name, busIdx, numChannels);
}

void LinkAudioHost::removeSink(const char* name) {
    mBridge.removeSink(name);
}

std::vector<LinkAudioHost::SinkInfo> LinkAudioHost::listSinks() const {
    return mBridge.listSinks();
}

// ─── Audio thread ───────────────────────────────────────────────────────────

void LinkAudioHost::setAudioFormat(ClockworkCore* core, uint32_t sampleRate, uint32_t allocatedInputChannels) {
    mBridge.setAudioFormat(core, sampleRate, allocatedInputChannels);
}

int64_t LinkAudioHost::blockHostMicros(double samplePosition, double sampleRate) {
    return mBlockStamp.stamp(mClock.linkSession().linkClockMicrosRaw(), samplePosition,
                             sampleRate, mClock.freewheelClock());
}

void LinkAudioHost::resetBlockClock() {
    mBlockStamp.reset();
}

void LinkAudioHost::dateReads(uint64_t nextReadHostMicros) {
    mBridge.dateReads(nextReadHostMicros);
}

void LinkAudioHost::publishAuxSinks(const float* busPool, uint32_t blockSize,
                                    uint32_t numBuses, uint32_t sampleRate,
                                    uint64_t hostMicrosForBufferBegin, double quantum) {
    mBridge.publishAuxSinks(busPool, blockSize, numBuses, sampleRate,
                            hostMicrosForBufferBegin, quantum);
}

bool LinkAudioHost::publishAudioBlock(const float* leftChannel, const float* rightChannel,
                                      size_t numFrames, uint32_t sampleRate,
                                      uint64_t hostMicrosForBufferBegin, double quantum) {
    return mBridge.publishAudioBlock(leftChannel, rightChannel, numFrames, sampleRate,
                                     hostMicrosForBufferBegin, quantum);
}

void LinkAudioHost::publishMetrics(PerformanceMetrics* m) {
    if (!m) return;
    // The no-op bridge returns defaults / false try-reads, so these fields
    // hold their last value on a build without Link Audio.
    m->link_audio_publish.store(mBridge.isPublishEnabled() ? 1u : 0u,
                                std::memory_order_relaxed);
    uint32_t sinkCount = 0;
    if (mBridge.tryReadSinkCount(sinkCount))
        m->link_audio_sinks.store(sinkCount, std::memory_order_relaxed);
    link_audio::InputHealth health;
    if (mBridge.tryReadInputHealth(health)) {
        m->link_audio_in_channels.store(health.inChannels, std::memory_order_relaxed);
        m->link_audio_stream_rate.store(health.streamRate, std::memory_order_relaxed);
        m->link_audio_drift_ppm.store(health.driftPpm, std::memory_order_relaxed);
        m->link_audio_buffered_ms.store(health.bufferedMs, std::memory_order_relaxed);
        // The slot is 32 bits: a day of missing audio at 48 kHz fills it, and
        // it stays full rather than starting again from nothing.
        m->link_audio_underruns.store(
            static_cast<uint32_t>(std::min<uint64_t>(health.underruns, UINT32_MAX)),
            std::memory_order_relaxed);
    }
}

// ─── Visibility protocol ────────────────────────────────────────────────────
// Sinks and subscriptions bind to the session's current substrate
// (session-scoped channel ids), so they drop before the session moves and
// the main sink comes back — if publishing is on — once it is up again. The
// app re-adds inputs and aux sinks after a transition.

void LinkAudioHost::linkWillChangeVisibility() {
    mBridge.resetForVisibilityChange();
}

void LinkAudioHost::linkDidEnable() {
    mBridge.ensureMainSink();
}
