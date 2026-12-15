// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * ControlRing.h — the control pass's drain of an engine's control ring.
 *
 * Every engine has the ring (lanes.h; docs/RESTARTS.md, "The control ring"):
 * clockwork's own control verbs wait in it for a pass off the audio thread.
 * Whoever runs that pass drains it through here, so there is one drain: a
 * booted engine's (ClockworkEngine), whose clients write the ring, and an
 * attached engine's that asked for a control side (embed/EmbedControl.h),
 * whose audio thread does.
 */
#pragma once

#include "IngressCallCtx.h"
#include "RingReader.h"
#include "clockwork_core.h"

#include <cstdint>
#include <cstring>
#include <functional>

namespace clockwork {

// Register the drain of `core`'s control ring on `reader` (before it starts,
// as every drain is): each verb, in the order it was written, to `each`, with
// the token it was written with. A verb in this ring has no time of its own
// and belongs to no block.
//
// A VERB WAITS FOR ROOM FOR ITS ANSWERS. They go out through the engine's
// NRT egress ring, which refuses a frame it has no room for, and nothing
// paces the verbs in the control ring: a run of verbs whose answers are
// larger than they are would fill it, and the answers (and the log line
// reporting the loss) would be dropped. So a verb stays in the control ring
// while the egress ring lacks the room (ring_drain.h, Retain), and the read
// that makes the room wakes the pass (clockwork_egress_nrt_room). The room
// asked for is clockwork::answerRoom of the ring (shared_memory.h).
//
// ONLY A VERB WHOSE ADDRESS ENDS INSIDE IT reaches `each` (addressEnds).
// Every handler reads the address as a C string, and what writes the ring
// is not always clockwork: a booted engine's peer writes it directly, and a
// sandboxed engine whose memory is corrupted can forward anything. Any other
// verb is dropped unanswered, as OscIngress::ingest drops it.
//
// `alsoWaits`, when given, is asked the same of a ring the answers go on to
// (a peer's reply ring): true holds the verb back, and whoever makes that
// room wakes the pass.
void drainControlRing(RingReader& reader, ClockworkCore* core,
                      std::function<void(const DrainCallCtx&, const uint8_t*, uint32_t)> each,
                      std::function<bool(uint32_t answerRoom)> alsoWaits = {});

// Whether a verb's address ends inside its `n` bytes. Both drains of the
// control ring ask it: this one and the sandboxed core's
// (src/sandbox/sandbox_control.cpp).
inline bool addressEnds(const uint8_t* d, uint32_t n) {
    return n != 0 && std::memchr(d, '\0', n) != nullptr;
}

} // namespace clockwork
