// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron
/*
    clockwork
    Copyright (c) 2025 Sam Aaron


    Message-framed ring buffer primitives: the 16-byte frame header and the magic
    constants shared by the writer (RingBufferWriter.h) and the reader
    (ring_drain.h). Frames never wrap the ring boundary — a frame that would cross
    the end is preceded by a PADDING_MAGIC marker and restarts at offset 0.
    This is the only definition of the frame. Clients in other languages reach
    it through src/clockwork_client.h rather than restating it — except a
    browser thread outside the audio worklet, which cannot run the C and uses
    js/lib/ring.js (docs/THREADS.md), held to this by the ring tests.
*/

#pragma once

#include <cstdint>

// 16-byte frame header; payload follows.
struct alignas(4) Message {
    uint32_t magic;       // MESSAGE_MAGIC for validation
    uint32_t length;      // total frame size including this header
    uint32_t sequence;    // sequence number for ordering
    uint32_t token;    // writer/token (web: 0 = main thread, 1+ =
                          // workers; native: the transport token)
    // payload follows (binary data — OSC on every ring here)
};

// Bytes waiting in a ring of `size` bytes whose writer is at `head` and
// whose reader has given back up to `tail` (head == tail is empty). The one
// formula for a ring's fill.
inline uint32_t ring_used_bytes(uint32_t head, uint32_t tail, uint32_t size) {
    return (head - tail + size) % size;
}

// Free bytes in that ring: a full ring keeps one byte. The one formula every
// writer and every room check uses.
inline uint32_t ring_free_bytes(uint32_t head, uint32_t tail, uint32_t size) {
    return size - ring_used_bytes(head, tail, size) - 1;
}

// Whether a frame of `footprint` bytes (its 4-aligned size) fits a ring of
// `size` bytes now: in its free space, and in one piece — before the end of
// the ring, or, when it would cross the end, at the front, before the tail
// (frames never wrap). The one fit test every writer and every room check
// uses.
inline bool ring_fits(uint32_t head, uint32_t tail, uint32_t size, uint32_t footprint) {
    if (footprint > ring_free_bytes(head, tail, size)) return false;
    if (footprint <= size - head) return true;
    const uint32_t front = tail > 0 ? tail - 1 : 0;
    return footprint <= front;
}

// The largest message a ring of `size` bytes always takes when it is empty, wherever its writer is. Frames never wrap,
// so with the writer halfway round, the room before the end and the room at the front are each half the ring. A
// larger message can stay unwritable in an empty ring for good, so a writer refuses it as too big rather than as
// full. `size` is a multiple of 16 (shared_memory.h), so half of it is a multiple of 4: no alignment to round.
inline uint32_t ring_max_message(uint32_t size) {
    return size / 2 - static_cast<uint32_t>(sizeof(Message));
}

// The engine's replies carry the engine's time. In the RT out ring, the NRT out ring and a peer's reply ring, a
// frame's payload starts with REPLY_TIME_BYTES: the engine's time when it wrote the frame (NTP 32.32, little-endian),
// and the OSC follows. A reader takes the time off and passes it on with the message (clockwork_client.h,
// ClockworkClientMessage::ntp). The arena's table gives the number of such bytes in a ring's frames
// (CLOCKWORK_GEOM_RING_TIME_BYTES): 8 for those rings, 0 for the rings that carry messages to the engine.
constexpr uint32_t REPLY_TIME_BYTES = 8;

constexpr uint32_t MESSAGE_MAGIC = 0xDEADBEEF;
constexpr uint32_t PADDING_MAGIC = 0xBADDCAFE;  // end-of-ring pad marker; frame restarts at offset 0
