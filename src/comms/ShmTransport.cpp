// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2025 Sam Aaron
/*
 * ShmTransport.cpp — see ShmTransport.h. A reply-ring frame is laid out as a
 * frame of the engine's two out rings is (ring/ring.h): the Message header
 * carrying the token, the engine's time when it wrote the reply
 * (REPLY_TIME_BYTES), then the OSC. The peer drains them with the stock
 * reader protocol and takes the time off.
 */
#include "ShmTransport.h"

#include "RingBufferWriter.h"

bool ShmTransport::writeReply(const uint8_t* data, uint32_t size, uint32_t token, uint64_t ntp) {
    auto* slot = mPlaneSlot.load(std::memory_order_acquire);
    if (!slot) return false;
    ShmPeerPlaneHeader* plane = slot->load(std::memory_order_acquire);
    if (!plane) return false;
    const RingPart framed[] = { { &ntp, REPLY_TIME_BYTES }, { data, size } };
    bool ok = RingBufferWriter::write(
        shm_peer_rep_ring(plane), SHM_PEER_REP_RING_SIZE,
        &plane->rep_head, &plane->rep_tail, &plane->rep_sequence,
        &mRepWriteLock,
        framed, 2, token);
    if (!ok)
        plane->rep_dropped.fetch_add(1, std::memory_order_relaxed);
    return ok;
}
