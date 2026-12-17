/* The layout probe: every struct's size and every field's offset, as the C
 * compiler sees the real headers. tests/layout.rs compiles and runs this
 * and compares each line with what the Rust declarations say. */
#include <stddef.h>
#include <stdio.h>
#include "dsp_api.h"
#include "clockwork_client.h"
#include "clockwork_event_sink.h"
#include "lanes/lanes.h"
#include "clockwork_arena.h"
#include "clockwork_embed.h"
#include "params/clockwork_params.h"

#define S(T)     printf("size %s %zu\n", #T, sizeof(T))
#define F(T, f)  printf("field %s %s %zu\n", #T, #f, offsetof(T, f))

int main(void) {
    S(DspConfig);
    F(DspConfig, sample_rate); F(DspConfig, block_size); F(DspConfig, max_input_channels);
    F(DspConfig, max_output_channels); F(DspConfig, clock); F(DspConfig, channel_map);
    F(DspConfig, shm_window); F(DspConfig, shm_window_bytes); F(DspConfig, persistent);
    F(DspConfig, persistent_bytes); F(DspConfig, memory); F(DspConfig, memory_bytes);
    F(DspConfig, memory_bulk); F(DspConfig, memory_bulk_bytes); F(DspConfig, assets);
    F(DspConfig, assets_bytes); F(DspConfig, returns); F(DspConfig, returns_bytes);
    F(DspConfig, guest_config); F(DspConfig, guest_config_bytes);
    F(DspConfig, fp_env);

    S(DspHost);
    F(DspHost, ctx); F(DspHost, emit_osc); F(DspHost, log); F(DspHost, open_sink);
    F(DspHost, send_sink); F(DspHost, free_bytes); F(DspHost, asset_release);
    F(DspHost, alloc_bytes); F(DspHost, tap_open); F(DspHost, tap_write); F(DspHost, tap_close);
    F(DspHost, flush_schedule); F(DspHost, param_define); F(DspHost, param_value); F(DspHost, param_set);
    F(DspHost, metric);
    S(ClockworkBlockTime);
    F(ClockworkBlockTime, struct_bytes); F(ClockworkBlockTime, output_latency_frames); F(ClockworkBlockTime, audio_frames);
    F(ClockworkBlockTime, wall_ntp); F(ClockworkBlockTime, monotonic_secs); F(ClockworkBlockTime, link_host_micros);
    F(ClockworkBlockTime, block_ntp); F(ClockworkBlockTime, block_host_micros);
    S(ClockworkParamEntry);
    F(ClockworkParamEntry, live); F(ClockworkParamEntry, id); F(ClockworkParamEntry, kind); F(ClockworkParamEntry, unit);
    F(ClockworkParamEntry, flags); F(ClockworkParamEntry, group); F(ClockworkParamEntry, min); F(ClockworkParamEntry, max);
    F(ClockworkParamEntry, def); F(ClockworkParamEntry, definer); F(ClockworkParamEntry, name); F(ClockworkParamEntry, taper); F(ClockworkParamEntry, role); F(ClockworkParamEntry, text); F(ClockworkParamEntry, text_bytes); F(ClockworkParamEntry, reserved);
    S(ClockworkParamsHeader);
    F(ClockworkParamsHeader, magic); F(ClockworkParamsHeader, version); F(ClockworkParamsHeader, capacity);
    F(ClockworkParamsHeader, count); F(ClockworkParamsHeader, generation); F(ClockworkParamsHeader, values_offset);
    F(ClockworkParamsHeader, entries_offset); F(ClockworkParamsHeader, entry_bytes); F(ClockworkParamsHeader, text_offset); F(ClockworkParamsHeader, text_capacity); F(ClockworkParamsHeader, text_used); F(ClockworkParamsHeader, reserved);
    S(DspTapHandle);
    F(DspTapHandle, slot); F(DspTapHandle, data); F(DspTapHandle, channels); F(DspTapHandle, max_frames);

    S(DspInfo);
    F(DspInfo, name); F(DspInfo, version); F(DspInfo, holds_schedule);
    F(DspInfo, memory_bytes_wanted); F(DspInfo, memory_bulk_bytes_wanted); F(DspInfo, wants_events);
    F(DspInfo, window_magic); F(DspInfo, window_version); F(DspInfo, survives); F(DspInfo, instances);

    S(ClockworkAsset);
    F(ClockworkAsset, struct_bytes); F(ClockworkAsset, id); F(ClockworkAsset, kind);
    F(ClockworkAsset, token); F(ClockworkAsset, bytes); F(ClockworkAsset, byte_count);
    F(ClockworkAsset, channels); F(ClockworkAsset, frames); F(ClockworkAsset, sample_rate);

    S(ClockworkClientInfo);
    F(ClockworkClientInfo, struct_bytes); F(ClockworkClientInfo, abi_version);
    F(ClockworkClientInfo, engine_version); F(ClockworkClientInfo, features);
    F(ClockworkClientInfo, sample_rate); F(ClockworkClientInfo, block_frames);
    F(ClockworkClientInfo, input_channels); F(ClockworkClientInfo, output_channels);
    F(ClockworkClientInfo, send_ring_bytes); F(ClockworkClientInfo, max_message_bytes);

    S(ClockworkClientMessage);
    F(ClockworkClientMessage, bytes); F(ClockworkClientMessage, length);
    F(ClockworkClientMessage, token); F(ClockworkClientMessage, sequence);
    F(ClockworkClientMessage, ntp);

    S(ClockworkRegion);
    F(ClockworkRegion, base); F(ClockworkRegion, bytes); F(ClockworkRegion, writable);
    S(ClockworkScopeShape);
    F(ClockworkScopeShape, struct_bytes); F(ClockworkScopeShape, slot_count); F(ClockworkScopeShape, slot_bytes);
    F(ClockworkScopeShape, header_bytes); F(ClockworkScopeShape, frames); F(ClockworkScopeShape, channels);
    S(ClockworkCopyWant);
    F(ClockworkCopyWant, source); F(ClockworkCopyWant, slot); F(ClockworkCopyWant, frames);
    S(ClockworkCopyHeader);
    F(ClockworkCopyHeader, magic); F(ClockworkCopyHeader, version); F(ClockworkCopyHeader, bytes);
    F(ClockworkCopyHeader, generation); F(ClockworkCopyHeader, arena_bytes); F(ClockworkCopyHeader, metrics_bytes);
    F(ClockworkCopyHeader, windows); F(ClockworkCopyHeader, params_bytes);
    F(ClockworkCopyHeader, state_bytes); F(ClockworkCopyHeader, serial);
    S(ClockworkCopyState);
    F(ClockworkCopyState, arena_bytes); F(ClockworkCopyState, audio_offset); F(ClockworkCopyState, audio_bytes);
    F(ClockworkCopyState, state_end);
    S(ClockworkCopyWindow);
    F(ClockworkCopyWindow, source); F(ClockworkCopyWindow, slot); F(ClockworkCopyWindow, channels);
    F(ClockworkCopyWindow, frames); F(ClockworkCopyWindow, activations); F(ClockworkCopyWindow, _reserved);
    F(ClockworkCopyWindow, write_position);

    S(ClockworkClientClock);
    F(ClockworkClientClock, struct_bytes); F(ClockworkClientClock, bpm);
    F(ClockworkClientClock, beat_origin_ntp); F(ClockworkClientClock, is_playing_at_ntp);
    F(ClockworkClientClock, is_playing); F(ClockworkClientClock, flags);
    F(ClockworkClientClock, meter_num); F(ClockworkClientClock, meter_den);

    S(ClockworkClientSampleClock);
    F(ClockworkClientSampleClock, struct_bytes); F(ClockworkClientSampleClock, sample_rate);
    F(ClockworkClientSampleClock, engine_frames); F(ClockworkClientSampleClock, dac_ntp);
    F(ClockworkClientSampleClock, output_latency_frames);

    S(ClockworkAudioTapReader);
    F(ClockworkAudioTapReader, struct_bytes); F(ClockworkAudioTapReader, slot);
    F(ClockworkAudioTapReader, _internal); F(ClockworkAudioTapReader, _ring_frames);

    S(ClockworkTimetag); F(ClockworkTimetag, ntp);
    S(ClockworkSinkStats);
    F(ClockworkSinkStats, sent); F(ClockworkSinkStats, dropped); F(ClockworkSinkStats, late);
    F(ClockworkSinkStats, scheduled); F(ClockworkSinkStats, cancelled);

    S(ClockworkStatus); S(ClockworkRegionId); S(ClockworkSinkKind); S(ClockworkSink);

    /* The enumerators, so a renumbering is caught as well as a reshaping. */
    printf("const CLOCKWORK_E_NOMEM %d\n", (int)CLOCKWORK_E_NOMEM);
    printf("const CLOCKWORK_E_NO_INSTANCE %d\n", (int)CLOCKWORK_E_NO_INSTANCE);
    printf("const CLOCKWORK_E_TIMEOUT %d\n", (int)CLOCKWORK_E_TIMEOUT);
    printf("const CLOCKWORK_WAIT_FOREVER %lld\n", (long long)CLOCKWORK_WAIT_FOREVER);
    printf("const CLOCKWORK_AUDIENCE_PUBLIC %d\n", (int)CLOCKWORK_AUDIENCE_PUBLIC);
    printf("const CLOCKWORK_AUDIENCE_TRANSPORT %d\n", (int)CLOCKWORK_AUDIENCE_TRANSPORT);
    printf("const CLOCKWORK_GEOM_WINDOW_VERSION %d\n", (int)CLOCKWORK_GEOM_WINDOW_VERSION);
    printf("const CLOCKWORK_REGION_EGRESS %d\n", (int)CLOCKWORK_REGION_EGRESS);
    printf("const CLOCKWORK_REGION_NATIVE_STATS %d\n", (int)CLOCKWORK_REGION_NATIVE_STATS);
    printf("const CLOCKWORK_REGION_PARAMS %d\n", (int)CLOCKWORK_REGION_PARAMS);
    printf("const kClockworkSinkOsc %d\n", (int)kClockworkSinkOsc);
    printf("const CLOCKWORK_FEATURE_SCHEDULER %d\n", (int)CLOCKWORK_FEATURE_SCHEDULER);
    printf("const CLOCKWORK_WANTS_OSC %d\n", (int)CLOCKWORK_WANTS_OSC);
    printf("const CLOCKWORK_ASSET_AUDIO_F32 %d\n", (int)CLOCKWORK_ASSET_AUDIO_F32);
    printf("const DSP_FP_ENV_FLUSH_TO_ZERO %d\n", (int)DSP_FP_ENV_FLUSH_TO_ZERO);
    printf("const CLOCKWORK_CLIENT_ABI_VERSION %d\n", (int)CLOCKWORK_CLIENT_ABI_VERSION);
    printf("const CLOCKWORK_RESERVED_LANES_MAX %d\n", (int)CLOCKWORK_RESERVED_LANES_MAX);
    S(ClockworkArenaEntry);
    F(ClockworkArenaEntry, id); F(ClockworkArenaEntry, offset); F(ClockworkArenaEntry, bytes);
    F(ClockworkArenaEntry, owner); F(ClockworkArenaEntry, audience); F(ClockworkArenaEntry, cadence);
    F(ClockworkArenaEntry, tier); F(ClockworkArenaEntry, lifetime); F(ClockworkArenaEntry, geom);
    S(ClockworkArenaAreaEntry);
    F(ClockworkArenaAreaEntry, area); F(ClockworkArenaAreaEntry, space); F(ClockworkArenaAreaEntry, base_lo);
    F(ClockworkArenaAreaEntry, base_hi); F(ClockworkArenaAreaEntry, bytes_lo); F(ClockworkArenaAreaEntry, bytes_hi);
    S(ClockworkEmbedConfig);
    F(ClockworkEmbedConfig, struct_bytes); F(ClockworkEmbedConfig, sample_rate); F(ClockworkEmbedConfig, block_size);
    F(ClockworkEmbedConfig, input_channels); F(ClockworkEmbedConfig, output_channels);
    F(ClockworkEmbedConfig, max_render_frames); F(ClockworkEmbedConfig, app_name); F(ClockworkEmbedConfig, device);
    F(ClockworkEmbedConfig, profile); F(ClockworkEmbedConfig, flags); F(ClockworkEmbedConfig, driver);
    F(ClockworkEmbedConfig, assets_bytes); F(ClockworkEmbedConfig, returns_bytes); F(ClockworkEmbedConfig, guest_config);
    F(ClockworkEmbedConfig, time_origin_ntp);
    S(ClockworkProfile);
    F(ClockworkProfile, struct_bytes); F(ClockworkProfile, in_ring_bytes); F(ClockworkProfile, rt_out_ring_bytes);
    F(ClockworkProfile, nrt_out_ring_bytes); F(ClockworkProfile, scope_frames); F(ClockworkProfile, scope_channels);
    F(ClockworkProfile, tap_slots); F(ClockworkProfile, track_tap_slots); F(ClockworkProfile, tap_ring_frames);
    F(ClockworkProfile, window_bytes); F(ClockworkProfile, persist_bytes);
    S(ClockworkEmbedDevice);
    F(ClockworkEmbedDevice, struct_bytes); F(ClockworkEmbedDevice, driver); F(ClockworkEmbedDevice, device);
    F(ClockworkEmbedDevice, sample_rate); F(ClockworkEmbedDevice, buffer_frames); F(ClockworkEmbedDevice, block_frames);
    F(ClockworkEmbedDevice, input_channels); F(ClockworkEmbedDevice, output_channels);
    F(ClockworkEmbedDevice, output_latency_frames); F(ClockworkEmbedDevice, input_latency_frames);
    S(ClockworkEmbedMidi);
    F(ClockworkEmbedMidi, frame); F(ClockworkEmbedMidi, bytes); F(ClockworkEmbedMidi, length);
    S(ClockworkEmbedMidiStats);
    F(ClockworkEmbedMidiStats, struct_bytes); F(ClockworkEmbedMidiStats, in_dropped);
    F(ClockworkEmbedMidiStats, out_dropped); F(ClockworkEmbedMidiStats, out_late);
    F(ClockworkEmbedMidiStats, outlet_dropped); F(ClockworkEmbedMidiStats, outlet_missed);
    F(ClockworkEmbedMidiStats, outlets_idle);
    S(ClockworkMidiOutletCounts);
    F(ClockworkMidiOutletCounts, late); F(ClockworkMidiOutletCounts, dropped); F(ClockworkMidiOutletCounts, missed);
    S(ClockworkArenaHeader);
    F(ClockworkArenaHeader, magic); F(ClockworkArenaHeader, version); F(ClockworkArenaHeader, header_bytes);
    F(ClockworkArenaHeader, instance_id); F(ClockworkArenaHeader, arena_bytes); F(ClockworkArenaHeader, clockwork_bytes);
    F(ClockworkArenaHeader, guest_offset); F(ClockworkArenaHeader, guest_bytes); F(ClockworkArenaHeader, area_count);
    F(ClockworkArenaHeader, area_bytes); F(ClockworkArenaHeader, entry_count); F(ClockworkArenaHeader, entry_bytes);
    F(ClockworkArenaHeader, state); F(ClockworkArenaHeader, generation); F(ClockworkArenaHeader, reserved);
    F(ClockworkArenaHeader, areas); F(ClockworkArenaHeader, entries);
    printf("const CLOCKWORK_ARENA_MAGIC %u\n", (unsigned)CLOCKWORK_ARENA_MAGIC);
    printf("const CLOCKWORK_ARENA_VERSION %d\n", (int)CLOCKWORK_ARENA_VERSION);
    printf("const CLOCKWORK_ARENA_HEADER_BYTES %d\n", (int)CLOCKWORK_ARENA_HEADER_BYTES);
    printf("const CLOCKWORK_ARENA_MAX_ENTRIES %d\n", (int)CLOCKWORK_ARENA_MAX_ENTRIES);
    printf("const CLOCKWORK_TAP_SLOTS_MAX %d\n", (int)CLOCKWORK_TAP_SLOTS_MAX);
    printf("const CLOCKWORK_ARENA_CLOCKWORK_TAPS %d\n", (int)CLOCKWORK_ARENA_CLOCKWORK_TAPS);
    printf("const CLOCKWORK_OWNER_HOST %d\n", (int)CLOCKWORK_OWNER_HOST);
    printf("const CLOCKWORK_ARENA_GUEST_PERSIST %d\n", (int)CLOCKWORK_ARENA_GUEST_PERSIST);
    printf("const CLOCKWORK_ARENA_CLOCKWORK_IN_ARRIVALS %d\n", (int)CLOCKWORK_ARENA_CLOCKWORK_IN_ARRIVALS);
    printf("const CLOCKWORK_GEOM_RING_TIME_BYTES %d\n", (int)CLOCKWORK_GEOM_RING_TIME_BYTES);
    printf("const CLOCKWORK_GEOM_ARRIVALS_HEADER_BYTES %d\n", (int)CLOCKWORK_GEOM_ARRIVALS_HEADER_BYTES);
    printf("const CLOCKWORK_GUEST_METRICS %d\n", (int)CLOCKWORK_GUEST_METRICS);
    printf("const CLOCKWORK_GEOM_TAP_TRACK_FIRST %d\n", (int)CLOCKWORK_GEOM_TAP_TRACK_FIRST);
    printf("const CLOCKWORK_AREA_GUEST_PRIVATE %d\n", (int)CLOCKWORK_AREA_GUEST_PRIVATE);
    printf("const CLOCKWORK_AREA_GUEST_MEMORY_BULK %d\n", (int)CLOCKWORK_AREA_GUEST_MEMORY_BULK);
    printf("const CLOCKWORK_SPACE_PROCESS %d\n", (int)CLOCKWORK_SPACE_PROCESS);
    printf("const CLOCKWORK_CADENCE_BOOT %d\n", (int)CLOCKWORK_CADENCE_BOOT);
    printf("const CLOCKWORK_TIER_BULK %d\n", (int)CLOCKWORK_TIER_BULK);
    printf("const CLOCKWORK_LIFETIME_REBUILD %d\n", (int)CLOCKWORK_LIFETIME_REBUILD);
    printf("const CLOCKWORK_ARENA_MAX_AREAS %d\n", (int)CLOCKWORK_ARENA_MAX_AREAS);
    printf("const CLOCKWORK_ARENA_GEOM_WORDS %d\n", (int)CLOCKWORK_ARENA_GEOM_WORDS);
    printf("const CLOCKWORK_TAP_IN %d\n", (int)CLOCKWORK_TAP_IN);
    return 0;
}
