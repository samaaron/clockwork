// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * plugin_module.cpp — a plugin binary built on Clockwork as small as one can
 * be (clockwork_plugin_module, src/clockwork_plugin.h): one entry point, and
 * Clockwork inside, hidden. test_plugin_module.cpp loads two copies of it
 * into one process. The entry points after the first are for its case of two
 * modules' engines in one clock group, and for its case of a module unloaded
 * after an engine that took game controllers.
 */
#include "clockwork_plugin.h"
#include "clockwork_core.h"
#include "clockwork_embed.h"

#include <cstdint>
#include <cstring>
#include <vector>

namespace {
// /dummy/ping, as OSC: the address padded to four, then an empty type tag.
const char kPing[] = "/dummy/ping\0,\0\0\0";
}

// The id of the first core this module's Clockwork makes, which is 1 in a
// module whose Clockwork is its own; then an engine attached, rendered and
// asked for a pong. Negative when any of it fails.
CLOCKWORK_PLUGIN_ENTRY int clockwork_test_plugin_entry(void) {
    ClockworkStatus st = CLOCKWORK_OK;
    ClockworkCore* core = clockwork_core_new(&st);
    if (!core) return -1;
    const int id = static_cast<int>(clockwork_core_id(core));
    clockwork_core_close(core);

    ClockworkEmbedConfig cfg {};
    cfg.struct_bytes    = sizeof cfg;
    cfg.sample_rate     = 48000;
    cfg.output_channels = 2;
    ClockworkEmbed* e = clockwork_embed_attach(&cfg, &st);
    if (!e) return -2;
    ClockworkClient* client = clockwork_embed_client(e);
    if (clockwork_client_send(client, reinterpret_cast<const uint8_t*>(kPing), sizeof kPing - 1, 7) != CLOCKWORK_OK) {
        clockwork_embed_close(e);
        return -3;
    }
    const uint32_t block = clockwork_embed_block_size(e);
    std::vector<float> l(block), r(block);
    float* out[] = { l.data(), r.data() };
    bool pong = false;
    for (int b = 0; b < 8 && !pong; ++b) {
        clockwork_embed_render(e, out, 2, nullptr, 0, block);
        ClockworkClientMessage m[8];
        const uint32_t n = clockwork_client_poll(client, m, 8);
        for (uint32_t i = 0; i < n; ++i)
            pong = pong || (m[i].length > 11 && std::memcmp(m[i].bytes, "/dummy/pong", 11) == 0);
    }
    clockwork_embed_close(e);
    return pong ? id : -4;
}

// ── An engine in a clock group (clockwork_embed.h, clock_group) ───────────────
// Each module's Clockwork is its own, so two engines in two modules reach each
// other only through what Clockwork keeps between the binaries of one process.

namespace {
constexpr uint32_t kMostFrames = 1024;
struct GroupEngine {
    ClockworkEmbed* embed = nullptr;
    std::vector<float> l = std::vector<float>(kMostFrames), r = std::vector<float>(kMostFrames);
};
} // namespace

// An engine attached in clock group `group`, its own origin `origin`. Null
// when it could not be.
CLOCKWORK_PLUGIN_ENTRY void* clockwork_test_plugin_group_attach(uint64_t group, double origin) {
    ClockworkEmbedConfig cfg {};
    cfg.struct_bytes      = sizeof cfg;
    cfg.sample_rate       = 48000;
    cfg.output_channels   = 2;
    cfg.max_render_frames = kMostFrames;
    cfg.time_origin_ntp   = origin;
    cfg.clock_group       = group;
    ClockworkStatus st = CLOCKWORK_OK;
    ClockworkEmbed* embed = clockwork_embed_attach(&cfg, &st);
    if (!embed) return nullptr;
    auto* engine = new GroupEngine;
    engine->embed = embed;
    return engine;
}

// One of the host's audio cycles: its stamp, and `frames` rendered. The
// engine's time for the next frame it will hand its host; below 0 when it
// could not render.
CLOCKWORK_PLUGIN_ENTRY double clockwork_test_plugin_group_render(void* engine, double stamp, uint32_t frames) {
    auto* e = static_cast<GroupEngine*>(engine);
    if (!e || frames == 0 || frames > kMostFrames) return -1.0;
    float* out[] = { e->l.data(), e->r.data() };
    if (clockwork_embed_stamp(e->embed, stamp) != CLOCKWORK_OK) return -2.0;
    if (clockwork_embed_render(e->embed, out, 2, nullptr, 0, frames) != frames) return -3.0;
    return clockwork_embed_time(e->embed, 0);
}

CLOCKWORK_PLUGIN_ENTRY void clockwork_test_plugin_group_close(void* engine) {
    auto* e = static_cast<GroupEngine*>(engine);
    if (!e) return;
    clockwork_embed_close(e->embed);
    delete e;
}

// An engine that takes game controllers (CLOCKWORK_EMBED_GAMEPAD): attached,
// rendered once and closed. 1 when all of that worked, 0 in a build with no
// gamepad subsystem, negative for the step that failed. test_plugin_module.cpp
// then unloads this module, so nothing this started may still be running.
CLOCKWORK_PLUGIN_ENTRY int clockwork_test_plugin_gamepad_engine(void) {
#ifndef CLOCKWORK_GAMEPAD
    return 0;
#else
    ClockworkEmbedConfig cfg {};
    cfg.struct_bytes      = sizeof cfg;
    cfg.sample_rate       = 48000;
    cfg.output_channels   = 2;
    cfg.max_render_frames = kMostFrames;
    cfg.flags             = CLOCKWORK_EMBED_GAMEPAD;
    ClockworkStatus st = CLOCKWORK_OK;
    ClockworkEmbed* embed = clockwork_embed_attach(&cfg, &st);
    if (!embed) return -1;
    std::vector<float> l(kMostFrames), r(kMostFrames);
    float* out[] = { l.data(), r.data() };
    const bool rendered = clockwork_embed_render(embed, out, 2, nullptr, 0, 128) == 128;
    clockwork_embed_close(embed);
    return rendered ? 1 : -2;
#endif
}
