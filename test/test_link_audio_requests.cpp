// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_link_audio_requests.cpp — tests for Link's Receivers with
 * external/link-linkaudio-late-requester.patch applied.
 *
 * A subscriber sends a ChannelRequest when it subscribes, then again every
 * 5 s. On the publisher, Receivers::receive() calls GetSender::forPeer() for
 * the subscriber and stores the result with the request.
 * Receivers::operator() sends each audio buffer to every stored request that
 * has a send handler.
 *
 * forPeer() returns nothing until the subscriber's announcement has arrived,
 * and the request can arrive first. Without the patch, that request gets no
 * audio until the next request 5 s later. Sonic Pi's test_link_audio.rb hit
 * this in 6 runs of 8. With the patch, operator() calls forPeer() again while
 * the send handler is empty.
 *
 * The cases drive Receivers directly on Link's serial test context: a fake
 * clock and no network.
 */
#include <catch2/catch_test_macros.hpp>

#include "native/LinkAudioBridge.h"   // defines CLOCKWORK_LINK_AUDIO

#if CLOCKWORK_LINK_AUDIO

#include <ableton/link_audio/Receivers.hpp>
#include <ableton/test/serial_io/Fixture.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>

namespace {

using ableton::link_audio::ChannelRequest;
using ableton::link_audio::Id;

// Counts the buffers sent to one peer.
struct SendHandler
{
    void operator()(const uint8_t*, size_t) { ++*sent; }
    size_t* sent;
};

// Stands in for Link's Controller::GetSender. forPeer() finds only the peers
// in `known`, the way the real one finds only peers whose announcement has
// arrived.
struct Peers
{
    std::optional<SendHandler> forPeer(const Id& id)
    {
        const auto it = known.find(id);
        return it != known.end() ? std::optional{it->second} : std::nullopt;
    }
    std::optional<SendHandler> forChannel(const Id&) { return std::nullopt; }

    std::map<Id, SendHandler> known;
};

using Receivers = ableton::link_audio::Receivers<Peers&, ableton::test::serial_io::Context>;

const Id kChannel   = Id{{{0, 0, 0, 0, 0, 0, 0, 1}}};
const Id kRequester = Id{{{0, 0, 0, 0, 0, 0, 0, 2}}};
constexpr uint8_t kTtl = 5;   // the ttl SourceProcessor puts on its requests

} // namespace

TEST_CASE("Link Audio: a request that arrives before forPeer() finds the subscriber gets buffers once it does",
          "[link-audio][requests]")
{
    ableton::test::serial_io::Fixture io;
    Peers peers;
    Receivers receivers(ableton::util::injectVal(io.makeIoContext()), ableton::util::injectRef(peers));
    size_t sent = 0;

    receivers.receiveChannelRequest(ChannelRequest{kRequester, kChannel}, kTtl);
    receivers(nullptr, 0);
    CHECK(sent == 0);   // forPeer() returned nothing, so there is nowhere to send

    io.advanceTime(std::chrono::milliseconds(250));   // the subscriber's announcement arrives
    peers.known[kRequester] = SendHandler{&sent};

    receivers(nullptr, 0);
    receivers(nullptr, 0);
    CHECK(sent == 2);
}

TEST_CASE("Link Audio: a request from a subscriber that forPeer() already finds gets the first buffer",
          "[link-audio][requests]")
{
    ableton::test::serial_io::Fixture io;
    Peers peers;
    Receivers receivers(ableton::util::injectVal(io.makeIoContext()), ableton::util::injectRef(peers));
    size_t sent = 0;
    peers.known[kRequester] = SendHandler{&sent};

    receivers.receiveChannelRequest(ChannelRequest{kRequester, kChannel}, kTtl);
    receivers(nullptr, 0);
    CHECK(sent == 1);
}

TEST_CASE("Link Audio: a request is removed after its ttl even if forPeer() never found the subscriber",
          "[link-audio][requests]")
{
    ableton::test::serial_io::Fixture io;
    Peers peers;
    Receivers receivers(ableton::util::injectVal(io.makeIoContext()), ableton::util::injectRef(peers));
    size_t sent = 0;

    receivers.receiveChannelRequest(ChannelRequest{kRequester, kChannel}, kTtl);
    CHECK_FALSE(receivers.empty());

    io.advanceTime(std::chrono::seconds(kTtl + 1));
    CHECK(receivers.empty());

    peers.known[kRequester] = SendHandler{&sent};
    receivers(nullptr, 0);
    CHECK(sent == 0);
}

#endif // CLOCKWORK_LINK_AUDIO
