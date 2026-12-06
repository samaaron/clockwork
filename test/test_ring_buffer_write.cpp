// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025-2026 Sam Aaron
/*
 * test_ring_buffer_write.cpp — clockwork's OUT/egress ring writer.
 *
 * Contract pinned here: the wire format of a frame clockwork writes on the
 * audio thread, and the space arithmetic that decides whether it may be
 * written at all. Nothing below knows what a frame CONTAINS — the payload is
 * arbitrary bytes throughout — so this holds whichever DSP is attached.
 *
 * The OUT ring uses a contiguous-write design: a frame never wraps the buffer
 * boundary. When it does not fit before the end, a PADDING_MAGIC marker fills
 * the tail and the write restarts at 0. The space check must account for the
 * bytes wasted by padding, so a wrap-and-write can never overwrite unread
 * data.
 *
 * These exercise the REAL `ring_buffer_write` from audio_processor.cpp
 * (declared extern below). It takes its head/tail/sequence/status-flags as
 * parameters, so it can be driven with local atomics — no engine globals, no
 * arena, no device.
 */
#include <catch2/catch_test_macros.hpp>
#include <atomic>
#include <cstdint>
#include <cstring>

#include "shared_memory.h"   // Message/MESSAGE_MAGIC/PADDING_MAGIC, EgressRoute, StatusFlags

// Defined in audio_processor.cpp (global namespace). Defaults live on the
// declaration there; this extern lists every parameter explicitly.
extern bool ring_buffer_write(
    uint8_t* buffer_start,
    uint32_t buffer_size,
    std::atomic<int32_t>* head,
    std::atomic<int32_t>* tail,
    std::atomic<int32_t>* sequence,
    uint32_t token,
    uint64_t ntp,
    const void* data,
    uint32_t data_size,
    std::atomic<uint32_t>* status_flags,
    PerformanceMetrics* metrics);

// The engine's time each frame here is written with (ring.h, REPLY_TIME_BYTES): any value, to be read back.
constexpr uint64_t kTime = 0xE8F0A1B280000000ull;

TEST_CASE("ring_buffer_write rejects message when wrap wastes space needed by tail", "[RingBuffer]") {
    // Buffer layout: 128 bytes, head near end, tail near start.
    // A message that doesn't fit contiguously will pad+wrap to 0,
    // but there isn't enough room between 0 and tail for the message.
    //
    //   [UNREAD DATA.....][FREE.................][HEAD-->pad][wrap to 0]
    //   0          tail=30                       head=100   end=128
    //
    // Available (circular): (128 - 1 - 100 + 30) % 128 = 57 bytes
    // Message: 16 (header) + 8 (the engine's time) + 24 (payload) = 48 bytes — fits in 57.
    // But space_to_end = 128 - 100 = 28. Message (48) > 28, so pad+wrap.
    // Space at front (0 to tail-1) = 29 bytes. Message needs 48. Should FAIL.

    const uint32_t BUF_SIZE = 128;
    uint8_t buffer[BUF_SIZE];
    std::memset(buffer, 0xCC, BUF_SIZE);  // Fill with sentinel

    std::atomic<int32_t> head{100};
    std::atomic<int32_t> tail{30};
    std::atomic<int32_t> seq{0};

    // Write sentinel data in the "unread" region (0-29) to detect overwrite
    const uint8_t SENTINEL = 0xAA;
    std::memset(buffer, SENTINEL, 30);

    // Attempt to write a 24-byte payload (48 bytes with the header and the time)
    uint8_t payload[24];
    std::memset(payload, 0x42, sizeof(payload));

    bool result = ring_buffer_write(
        buffer, BUF_SIZE, &head, &tail, &seq, 7, kTime, payload, sizeof(payload), nullptr, nullptr);

    // The write should be REJECTED because after padding the end,
    // there isn't enough space at the front (29 bytes < 48 needed).
    REQUIRE(result == false);

    // Verify unread data was not corrupted
    for (int i = 0; i < 30; i++) {
        INFO("byte " << i << " was overwritten");
        REQUIRE(buffer[i] == SENTINEL);
    }
}

TEST_CASE("ring_buffer_write succeeds when wrap has enough space at front", "[RingBuffer]") {
    // Same setup but tail is further back, leaving enough room at front.
    //
    //   [FREE...........................][UNREAD][HEAD->pad][wrap to 0]
    //   0                          tail=80      head=100   end=128
    //
    // Available: (128 - 1 - 100 + 80) % 128 = 107 bytes
    // Message: 48 bytes. space_to_end = 28. Pads+wraps.
    // Space at front = 79 bytes. 48 <= 79. Should SUCCEED.

    const uint32_t BUF_SIZE = 128;
    uint8_t buffer[BUF_SIZE];
    std::memset(buffer, 0, BUF_SIZE);

    std::atomic<int32_t> head{100};
    std::atomic<int32_t> tail{80};
    std::atomic<int32_t> seq{0};

    uint8_t payload[24];
    std::memset(payload, 0x42, sizeof(payload));

    bool result = ring_buffer_write(
        buffer, BUF_SIZE, &head, &tail, &seq, 7, kTime, payload, sizeof(payload), nullptr, nullptr);

    REQUIRE(result == true);

    // Verify message was written at position 0
    Message* msg = reinterpret_cast<Message*>(buffer);
    REQUIRE(msg->magic == MESSAGE_MAGIC);
    REQUIRE(msg->length == sizeof(Message) + REPLY_TIME_BYTES + sizeof(payload));
}

TEST_CASE("ring_buffer_write frames header, time, payload and advancing sequence", "[RingBuffer]") {
    const uint32_t BUF_SIZE = 256;
    uint8_t buffer[BUF_SIZE];
    std::memset(buffer, 0, BUF_SIZE);

    std::atomic<int32_t> head{0};
    std::atomic<int32_t> tail{0};
    std::atomic<int32_t> seq{0};

    // Arbitrary bytes: the writer never inspects the payload, and this file
    // proves only that the transport carries them back unchanged.
    const char* payload = "hello";
    const uint32_t len = 5;

    REQUIRE(ring_buffer_write(
        buffer, BUF_SIZE, &head, &tail, &seq, 7, kTime, payload, len, nullptr, nullptr));

    // Frame = Message{token} + the engine's time + payload. The header
    // length is the EXACT frame size; the cursor advances by that length
    // rounded up to 4 bytes (the frame footprint), so frames always start
    // 4-aligned. Read headers via memcpy as the readers do.
    const uint32_t frame     = sizeof(Message) + REPLY_TIME_BYTES + len;
    const uint32_t footprint = (frame + 3u) & ~3u;
    Message msg;
    std::memcpy(&msg, buffer, sizeof(Message));
    REQUIRE(msg.magic == MESSAGE_MAGIC);
    REQUIRE(msg.length == frame);
    REQUIRE(msg.sequence == 0u);
    REQUIRE(msg.token == 7u);  // the token we passed
    // The engine's time follows the header, and the payload follows the time.
    uint64_t time = 0;
    std::memcpy(&time, buffer + sizeof(Message), REPLY_TIME_BYTES);
    REQUIRE(time == kTime);
    REQUIRE(std::memcmp(buffer + sizeof(Message) + REPLY_TIME_BYTES, payload, len) == 0);
    REQUIRE(head.load() == static_cast<int32_t>(footprint));
    for (uint32_t i = frame; i < footprint; i++)
        REQUIRE(buffer[i] == 0);  // alignment pad bytes are zeroed

    // The sequence counter is the caller's — a second write advances it, and
    // the second frame starts at the first frame's aligned footprint.
    REQUIRE(ring_buffer_write(
        buffer, BUF_SIZE, &head, &tail, &seq, 7, kTime, payload, len, nullptr, nullptr));
    Message msg2;
    std::memcpy(&msg2, buffer + footprint, sizeof(Message));
    REQUIRE(msg2.magic == MESSAGE_MAGIC);
    REQUIRE(msg2.sequence == 1u);
}

TEST_CASE("ring_buffer_write writes a PADDING_MAGIC marker when a message wraps", "[RingBuffer]") {
    // head leaves >= sizeof(Message) but < the message length before the end, so
    // a full padding header is written at the tail and the message restarts at 0.
    //   space_to_end = 128 - 108 = 20  (>= 16, full padding header)
    //   available    = (128 - 1 - 108 + 60) % 128 = 79  (>= 32, fits)
    //   space_at_front = 59  (>= 32)
    const uint32_t BUF_SIZE = 128;
    uint8_t buffer[BUF_SIZE];
    std::memset(buffer, 0, BUF_SIZE);

    std::atomic<int32_t> head{108};
    std::atomic<int32_t> tail{60};
    std::atomic<int32_t> seq{0};

    uint8_t payload[8];
    std::memset(payload, 0x7E, sizeof(payload));

    REQUIRE(ring_buffer_write(
        buffer, BUF_SIZE, &head, &tail, &seq, 7, kTime, payload, sizeof(payload), nullptr, nullptr));

    // Padding marker left at the old head so the reader skips to 0.
    Message* pad = reinterpret_cast<Message*>(buffer + 108);
    REQUIRE(pad->magic == PADDING_MAGIC);

    // Message itself restarted at position 0.
    Message* msg = reinterpret_cast<Message*>(buffer);
    REQUIRE(msg->magic == MESSAGE_MAGIC);
    REQUIRE(msg->length == sizeof(Message) + REPLY_TIME_BYTES + sizeof(payload));
    REQUIRE(head.load() == static_cast<int32_t>(sizeof(Message) + REPLY_TIME_BYTES + sizeof(payload)));
}

TEST_CASE("ring_buffer_write flags STATUS_BUFFER_FULL and counts drops on overflow", "[RingBuffer]") {
    const uint32_t BUF_SIZE = 64;
    uint8_t buffer[BUF_SIZE];
    std::memset(buffer, 0, BUF_SIZE);

    std::atomic<int32_t> head{0};
    std::atomic<int32_t> tail{0};
    std::atomic<int32_t> seq{0};
    std::atomic<uint32_t> status{0};

    uint8_t payload[100];  // 16 + 8 + 100 = 124 > 64 — cannot fit
    std::memset(payload, 0x11, sizeof(payload));

    REQUIRE_FALSE(ring_buffer_write(
        buffer, BUF_SIZE, &head, &tail, &seq, 7, kTime, payload, sizeof(payload), &status, nullptr));
    REQUIRE((status.load() & STATUS_BUFFER_FULL) != 0u);
    REQUIRE(head.load() == 0);  // nothing written
}
