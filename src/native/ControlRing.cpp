// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * ControlRing.cpp — see ControlRing.h.
 */
#include "clockwork_prefix.h"
#include "ControlRing.h"

#include "core_state.h"             // arena_base, layout_of
#include "lanes/lanes_internal.h"   // clockwork_egress_nrt_room
#include "shared_memory.h"          // ControlRingCursors, answerRoom

#include <utility>

namespace clockwork {

void drainControlRing(RingReader& reader, ClockworkCore* core,
                      std::function<void(const DrainCallCtx&, const uint8_t*, uint32_t)> each,
                      std::function<bool(uint32_t)> alsoWaits) {
    uint8_t* const arena = arena_base(core);
    const Layout& L = layout_of(core);
    auto* ctl = reinterpret_cast<ControlRingCursors*>(arena + L.control_ring_start);
    const uint32_t room = answerRoom(L.profile.nrt_out_ring_bytes);
    reader.addDrain(
        arena + L.control_ring_start + CONTROL_RING_HEADER_SIZE,
        CONTROL_RING_SIZE - CONTROL_RING_HEADER_SIZE, &ctl->head, &ctl->tail,
        RingReader::OnMessageVerdict(
        [core, room, each = std::move(each), alsoWaits = std::move(alsoWaits)]
        (uint32_t token, const uint8_t* d, uint32_t n, uint32_t) {
            if (!addressEnds(d, n)) return ClockworkDrainVerdict::Consume;   // dropped unanswered
            if (!clockwork_egress_nrt_room(core, room)) return ClockworkDrainVerdict::Retain;
            if (alsoWaits && alsoWaits(room)) return ClockworkDrainVerdict::Retain;
            const DrainCallCtx cc{ token, {}, {} };
            each(cc, d, n);
            return ClockworkDrainVerdict::Consume;
        }),
        {});
}

} // namespace clockwork
