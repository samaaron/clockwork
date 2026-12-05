// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//
// clockwork_profile_default() and clockwork_profile_plugin() (clockwork_profile.h). They are in their own file so
// that a sandboxed build (src/sandbox) can compile them without the native core.
#include "clockwork_profile.h"
#include "shared_memory.h"

extern "C" {

static void fill_profile(ClockworkProfile* out, const clockwork::Profile& p) {
    if (!out || out->struct_bytes < sizeof(ClockworkProfile)) return;
    out->struct_bytes       = sizeof(ClockworkProfile);
    out->in_ring_bytes      = p.in_ring_bytes;
    out->rt_out_ring_bytes  = p.rt_out_ring_bytes;
    out->nrt_out_ring_bytes = p.nrt_out_ring_bytes;
    out->scope_frames       = p.scope_frames;
    out->scope_channels     = p.scope_channels;
    out->tap_slots          = p.tap_slots;
    out->track_tap_slots    = p.track_tap_slots;
    out->tap_ring_frames    = p.tap_ring_frames;
    out->window_bytes       = p.window_bytes;
    out->persist_bytes      = p.persist_bytes;
}

void clockwork_profile_default(ClockworkProfile* out) {
    fill_profile(out, clockwork::kDefaultProfile);   // default-layout-ok: what the call is for
}
void clockwork_profile_plugin(ClockworkProfile* out) { fill_profile(out, clockwork::kPluginProfile); }

}  // extern "C"
