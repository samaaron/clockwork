// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
// The handle behind clockwork_embed.h, shared by the attach path
// (clockwork_embed.cpp) and the device boot (native/ClockworkEmbedDevice.cpp).
#pragma once
#include "clockwork_core.h"
#include "clockwork_embed.h"
#include "clock/host_transport.h"   // HostWord
#include "embed/ClockGroup.h"
#include "embed/ClockMember.h"
#ifdef CLOCKWORK_GAMEPAD
#include "embed/EmbedControl.h"
#endif
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// A member of a clock group that has no engine (clockwork_clock_member_join). All but `group` are the audio thread's.
struct ClockworkClockMember {
    std::shared_ptr<clockwork::ClockGroup> group;
    clockwork::ClockMember clock;   // where it is in taking the group's clock
    double   origin = 0.0;          // its time for frame 0 of the count `served` keeps
    double   rate = 0.0;
    uint64_t served = 0;            // its count at the next frame its host will render
    bool     ran = false;           // it has rendered on a clock, so its origin is no longer its own to move
};

struct ClockworkEmbed {
    enum class Kind { Booted, Attached } kind = Kind::Attached;
    ClockworkClient* client = nullptr;
    bool ownsClient = false;        // attach opens one over the arena; boot borrows the engine's
    double   sampleRate = 0;
    uint32_t block = 0;
    uint32_t inChannels = 0, outChannels = 0;

    // The device host: the engine and how to close it, from the device TU.
    void* engine = nullptr;
    void (*closeEngine)(void*) = nullptr;
    ClockworkStatus (*deviceInfo)(void*, ClockworkEmbedDevice*) = nullptr;

    // The rendering host: two FIFOs, each `channels` rings of `capacity`
    // frames, and a clock. Sized at attach; never touched by an allocator
    // after.
    uint32_t capacity = 0;
    std::vector<float> outRing, inRing;
    uint32_t outHead = 0, outCount = 0;   // rendered, not yet served
    uint32_t inHead = 0,  inCount = 0;    // received, not yet ticked
    uint64_t rendered = 0;   // this host's count of the audio it has rendered: its block time's frames
    bool fromFrames = false; // frame-count mode: time_origin_ntp was set, so the wall clock is not read
    // Frame-count mode: the engine's time for frame 0 of the count `rendered`
    // keeps (clockwork_embed_time). The origin given at attach, and from 0
    // the frames this host has been handed; then, once the engine has joined
    // a clock group, the group's epoch, and the count the group's.
    double origin = 0.0;

    // The clock group, when the host named one (clock_group), and where this
    // engine is in taking its clock (ClockMember.h). All
    // but `group` are the audio thread's.
    std::shared_ptr<clockwork::ClockGroup> group;
    clockwork::ClockMember clock;
    bool   ticked = false;    // a block has been ticked, so the clock has been anchored
    bool   stamped = false;   // the host gave its time for the next render (clockwork_embed_stamp)
    double stamp = 0.0;
    // The timeline as this engine last gave it to the group, to give it again
    // only when it moves.
    bool     gaveTimeline = false;
    uint32_t gaveGeneration = 0;
    bool     gavePlaying = false;
    int32_t  gaveNum = 0, gaveDen = 0;
    // What the host has said of its transport (clockwork_embed_tempo and the
    // rest) and the core has not yet been given, one of each kind, its frame
    // in the count `rendered` keeps. Given to the core before the tick whose
    // block the frame is in, or the first after.
    struct Said { bool said = false; clockwork::HostWord word; };
    std::array<Said, 4> said {};   // by HostWord::Kind: tempo, meter, playing, beat

    // What the engine sent to the host's MIDI port and the host has not yet
    // asked for (clockwork_embed_midi_out): a ring, each with its frame in
    // the count `rendered` keeps. Sized here; never touched by an allocator.
    struct MidiOut { uint64_t frame = 0; uint8_t bytes[3] = {}; uint8_t length = 0; };
    static constexpr uint32_t kMidiOut = 1024;
    std::array<MidiOut, kMidiOut> midiOut {};
    uint32_t midiOutHead = 0, midiOutCount = 0;
    uint64_t midiOutDropped = 0;   // sent with the ring full
    // Its place among the engines whose clients' MIDI sends are copied to the
    // MIDI outlets of its clock group (MidiOutlet.h); -1: none.
    int midiSender = -1;
    uint32_t lastRender = 0;       // the frames of the render just done

    // The attach path's core, made and closed by this handle. A booted
    // handle's core is its engine's.
    ClockworkCore* core = nullptr;

#ifdef CLOCKWORK_GAMEPAD
    // The attach path's control side, when it asked for a subsystem that
    // needs one (CLOCKWORK_EMBED_GAMEPAD); null otherwise, and on a booted
    // handle, whose engine has its own.
    std::unique_ptr<EmbedControl> control;
#endif

    // The attach path's bulk lanes (docs/MEMORY.md), the assets area then the
    // returns area in one allocation, untouched until a client writes them;
    // and the guest's options. Both given to the core at every init, so a
    // reconfigure keeps them, and freed after the core.
    std::unique_ptr<uint8_t[]> lanes;
    uint32_t assetsBytes = 0, returnsBytes = 0;
    std::string guestConfig;
};
