// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * MidiOutlet.h — MIDI outlets: some of the MIDI channels a clock group's
 * engines send their host, sent out of another place in the host as well.
 *
 * A host gives each plugin one MIDI output, and some give it no choice of
 * channel: what a plugin sends on sixteen channels reaches another track as
 * one stream. An outlet is a second plugin's way round that. It has no
 * engine. It is a member of the engines' clock group (ClockMember.h), set to
 * some channels, and its render gives its own host what the engines' clients
 * sent on those channels, each message on the frame the engine gives it. The
 * engine's own MIDI output is as it is with no outlet.
 *
 * A SENDER is an engine of a clock group. What its clients send it is read
 * as it goes in (client_send_tap.h, `sent` below), and a channel message for
 * its host's MIDI port, or for every port, is copied to the outlets of its
 * group: one that "/clockwork/schedule" holds to a time, as the client
 * schedules it, which is before that time, and one sent as it stands. The
 * outlet holds the copy to its time. So an outlet rendered before the engine
 * in a cycle, or after, has the message on the same frame. A flush of what
 * the engine holds for its clients ("/clockwork/sched/flush", of the
 * "default" tag) discards the copies that have not yet come out. A host that
 * embeds an engine hands the outlets nothing itself.
 *
 * A copy's time is the send's own trailing timetag if it has one, else its
 * schedule's, else now: the first frame of the outlet's next render. One
 * difference from the engine: it refuses a send whose own timetag is for
 * later than the block it meets it in, and an outlet holds its copy to that
 * time.
 *
 * A WATCHED outlet is also told of every channel message the senders of its
 * group hand over, on any channel, and gives them as their times come
 * (clockwork_midi_outlet_seen): for a window that shows what is being sent.
 *
 * THREADS. An outlet's render is its host's audio thread's alone: it takes
 * no lock and allocates nothing. Everything else is any thread but that one,
 * and takes the table's lock for a few instructions. A client's send takes
 * it only for a message that may be a MIDI send or a flush, and only while
 * the process has an outlet.
 *
 * The outlets and senders of a process are kept in this binary. Two binaries
 * of one plugin in a process (its formats) each have their own, and do not
 * yet hand over to each other.
 */
#pragma once

#include "clockwork_embed.h"

#include "client_send_tap.h"
#include "clock/timetag.h"
#include "clockwork_prefix.h"
#include "host/osc_reader.h"
#include "midi_wire.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <vector>

namespace clockwork::midi_outlet {

// The most senders in a process, and for an outlet: the most messages on
// their way from the senders to its render, the most its render holds for
// their times, and the most it keeps for clockwork_midi_outlet_seen.
constexpr uint32_t kSenders = 64;
constexpr uint32_t kRing    = 1024;
constexpr uint32_t kStore   = 1024;
constexpr size_t   kSeen    = 2048;

// A channel message on its way out, with the time it is for and who sent it.
struct Held {
    double   time;       // NTP seconds; 0: now, the first frame of the next render
    uint64_t stops;      // the sender's count of stops as it was sent (Table::stops)
    uint8_t  sender;
    uint8_t  bytes[3];
    uint8_t  length;
};

} // namespace clockwork::midi_outlet

struct ClockworkMidiOutlet {
    using Held = clockwork::midi_outlet::Held;

    uint64_t group = 0;
    double   origin = 0.0;
    double   rate = 0.0;
    ClockworkClockMember* member = nullptr;
    std::atomic<uint16_t> channels { 0 };   // bit 0 is channel 1

    // From the senders to the render: written under the table's lock, one
    // writer at a time, and read by the render alone.
    std::array<Held, clockwork::midi_outlet::kRing> ring {};
    std::atomic<uint32_t> written { 0 }, read { 0 };

    // The render's alone: what it holds, in time order.
    std::array<Held, clockwork::midi_outlet::kStore> store {};
    uint32_t stored = 0;

    std::atomic<uint64_t> late { 0 }, dropped { 0 };

    // For a window (clockwork_midi_outlet_watch). `reached`: the time its
    // renders have got to, which is the time a message must be before to
    // have come out in them (0: none yet). `seen`, under the table's lock:
    // what it has been told of and clockwork_midi_outlet_seen has not given.
    std::atomic<bool> watched { false };
    std::atomic<double> reached { 0.0 };
    std::vector<Held> seen;

    bool join(ClockworkStatus* status) {
        member = clockwork_clock_member_join(group, rate, origin, status);
        return member != nullptr;
    }

    // Under the table's lock. False: it holds all it can, and the message is lost.
    bool push(const Held& held) {
        const uint32_t at = written.load(std::memory_order_relaxed);
        if (at - read.load(std::memory_order_acquire) == clockwork::midi_outlet::kRing) return false;
        ring[at % clockwork::midi_outlet::kRing] = held;
        written.store(at + 1, std::memory_order_release);
        return true;
    }
};

namespace clockwork::midi_outlet {

// An engine whose clients' MIDI sends are copied: under the table's lock.
struct Sender {
    bool        taken = false;
    uint64_t    group = 0;
    const void* base  = nullptr;   // its arena, which names it and is never read
    std::array<char, CLOCKWORK_MIDI_WIRE_PORT_MAX + 1> port {};   // its host's MIDI output; "": none
};

// The outlets and the senders of this binary.
struct Table {
    std::mutex lock;   // never the audio thread's
    std::vector<ClockworkMidiOutlet*> outlets;
    std::atomic<uint32_t> listening { 0 };   // how many outlets there are
    std::array<Sender, kSenders> senders {};
    // How many times each sender has stopped or gone. A render reads its
    // sender's count to tell a message handed over before a stop, which is
    // discarded, from one handed over since.
    std::array<std::atomic<uint64_t>, kSenders> stops {};
    // The copies of each sender's messages that were lost because an outlet
    // held all it could.
    std::array<std::atomic<uint64_t>, kSenders> dropped {};
};

inline Table& table() {
    static Table t;
    return t;
}

inline bool current(const Table& t, const Held& held) {
    return held.sender < kSenders && t.stops[held.sender].load(std::memory_order_acquire) == held.stops;
}

void sent(const void* base, const uint8_t* osc, uint32_t bytes);

inline ClockworkMidiOutlet* join(uint64_t group, double rate, double origin, ClockworkStatus* status) {
    auto* outlet = new (std::nothrow) ClockworkMidiOutlet();
    if (!outlet) {
        if (status) *status = CLOCKWORK_E_NOMEM;
        return nullptr;
    }
    outlet->group  = group;
    outlet->origin = origin;
    outlet->rate   = rate;
    if (!outlet->join(status)) {
        delete outlet;
        return nullptr;
    }
    Table& t = table();
    const std::lock_guard<std::mutex> lock(t.lock);
    t.outlets.push_back(outlet);
    t.listening.store(static_cast<uint32_t>(t.outlets.size()), std::memory_order_release);
    return outlet;
}

inline void leave(ClockworkMidiOutlet* outlet) {
    if (!outlet) return;
    {
        Table& t = table();
        const std::lock_guard<std::mutex> lock(t.lock);
        t.outlets.erase(std::remove(t.outlets.begin(), t.outlets.end(), outlet), t.outlets.end());
        t.listening.store(static_cast<uint32_t>(t.outlets.size()), std::memory_order_release);
    }
    clockwork_clock_member_leave(outlet->member);
    delete outlet;
}

// A member counts at one rate: it leaves, and joins again at the new one.
inline ClockworkStatus rate(ClockworkMidiOutlet* outlet, double rate) {
    if (!outlet) return CLOCKWORK_E_ARG;
    if (rate == outlet->rate) return CLOCKWORK_OK;
    ClockworkStatus status = CLOCKWORK_OK;
    ClockworkClockMember* member = clockwork_clock_member_join(outlet->group, rate, outlet->origin, &status);
    if (!member) return status;
    clockwork_clock_member_leave(outlet->member);
    outlet->member = member;
    outlet->rate   = rate;
    return CLOCKWORK_OK;
}

inline uint32_t render(ClockworkMidiOutlet* outlet, double stamp, uint32_t frames, ClockworkEmbedMidi* events, uint32_t capacity) {
    if (!outlet || !outlet->member || frames == 0) return 0;
    Table& t = table();
    // What the senders have handed over since the last render, each put in
    // its place by its time: after the ones for the same time, so that what
    // was sent first comes out first.
    const uint32_t written = outlet->written.load(std::memory_order_acquire);
    for (uint32_t at = outlet->read.load(std::memory_order_relaxed); at != written; ++at) {
        const Held& held = outlet->ring[at % kRing];
        if (!current(t, held)) continue;
        if (outlet->stored == kStore) {
            outlet->dropped.fetch_add(1, std::memory_order_relaxed);
            t.dropped[held.sender].fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        uint32_t place = outlet->stored;
        while (place > 0 && outlet->store[place - 1].time > held.time) --place;
        std::memmove(&outlet->store[place + 1], &outlet->store[place], sizeof(Held) * (outlet->stored - place));
        outlet->store[place] = held;
        ++outlet->stored;
    }
    outlet->read.store(written, std::memory_order_release);

    // The time of this render's first frame, on the clock the engines keep.
    // 0: the outlet is finding its place on that clock, and what it holds
    // waits for the next render.
    const double first = clockwork_clock_member_render(outlet->member, stamp, frames);
    if (first == 0.0) return 0;
    // A message comes out in this render when its nearest frame is one of
    // the render's (below).
    outlet->reached.store(first + (static_cast<double>(frames) - 0.5) / outlet->rate, std::memory_order_relaxed);

    uint32_t taken = 0, out = 0;
    for (; taken < outlet->stored && out < capacity; ++taken) {
        const Held& held = outlet->store[taken];
        if (!current(t, held)) continue;
        // The nearest frame to its time, as the engine finds the frame of a
        // message for its host's own port (clockwork_host_midi_out_route). A
        // time a hair before the next render's first frame is that frame,
        // and waits for it.
        // One for now is for this render's first frame.
        const double nearest = held.time == 0.0 ? 0.0 : std::floor((held.time - first) * outlet->rate + 0.5);
        if (nearest >= static_cast<double>(frames)) break;
        if (nearest < 0.0) outlet->late.fetch_add(1, std::memory_order_relaxed);
        ClockworkEmbedMidi& e = events[out++];
        e.frame = nearest < 0.0 ? 0u : static_cast<uint32_t>(nearest);
        std::memcpy(e.bytes, held.bytes, sizeof e.bytes);
        e.length = held.length;
    }
    outlet->stored -= taken;
    std::memmove(&outlet->store[0], &outlet->store[taken], sizeof(Held) * outlet->stored);
    return out;
}

inline void watch(ClockworkMidiOutlet* outlet, bool watched) {
    if (!outlet) return;
    Table& t = table();
    const std::lock_guard<std::mutex> lock(t.lock);
    outlet->watched.store(watched, std::memory_order_relaxed);
    if (watched) outlet->seen.reserve(kSeen);
    else outlet->seen.clear();
}

inline uint32_t seen(ClockworkMidiOutlet* outlet, ClockworkEmbedMidi* seen, uint32_t capacity) {
    if (!outlet || (!seen && capacity)) return 0;
    Table& t = table();
    const std::lock_guard<std::mutex> lock(t.lock);
    const double reached = outlet->reached.load(std::memory_order_relaxed);
    // What a Stop has discarded is forgotten. Of the rest, the ones whose
    // time has come are given, in time order.
    std::vector<Held> due, rest;
    for (const Held& held : outlet->seen) {
        if (!current(t, held)) continue;
        (held.time < reached ? due : rest).push_back(held);
    }
    std::stable_sort(due.begin(), due.end(), [](const Held& a, const Held& b) { return a.time < b.time; });
    const size_t given = std::min<size_t>(due.size(), capacity);
    for (size_t i = 0; i < given; ++i) {
        seen[i].frame = 0;
        std::memcpy(seen[i].bytes, due[i].bytes, sizeof seen[i].bytes);
        seen[i].length = due[i].length;
    }
    rest.insert(rest.end(), due.begin() + static_cast<std::ptrdiff_t>(given), due.end());
    outlet->seen.swap(rest);
    return static_cast<uint32_t>(given);
}

// An engine of `group`, whose arena is `base`, becomes a sender: its place
// among the table's, or -1 for no group or when the process has its 64.
inline int senderJoin(uint64_t group, const void* base) {
    if (group == 0u || !base) return -1;
    Table& t = table();
    const std::lock_guard<std::mutex> lock(t.lock);
    for (uint32_t i = 0; i < kSenders; ++i)
        if (!t.senders[i].taken) {
            t.senders[i] = Sender { true, group, base, {} };
            t.dropped[i].store(0, std::memory_order_relaxed);
            // From the first there is, a client's send is read (`sent`).
            clientSendTap().store(&sent, std::memory_order_release);
            return static_cast<int>(i);
        }
    return -1;
}

// What the sender's clients have sent that has not yet come out is discarded.
inline void senderStopped(int place) {
    if (place >= 0) table().stops[static_cast<uint32_t>(place)].fetch_add(1, std::memory_order_release);
}

inline void senderLeave(int place) {
    if (place < 0) return;
    senderStopped(place);
    Table& t = table();
    const std::lock_guard<std::mutex> lock(t.lock);
    t.senders[static_cast<uint32_t>(place)] = Sender {};
}

// The MIDI output port the sender's host has, by the name its clients send
// to. NULL or "": none, and nothing is copied.
inline void senderPort(int place, const char* name) {
    if (place < 0) return;
    Table& t = table();
    const std::lock_guard<std::mutex> lock(t.lock);
    auto& port = t.senders[static_cast<uint32_t>(place)].port;
    port.fill('\0');
    if (name) std::strncpy(port.data(), name, port.size() - 1);
}

inline uint64_t senderDropped(int place) {
    return place < 0 ? 0u : table().dropped[static_cast<uint32_t>(place)].load(std::memory_order_relaxed);
}

// Under the table's lock: a channel message of the sender at `place`, for
// `time` (0: now), to the outlets of its group that send its channel, and to
// the ones that are watched.
inline void hand(Table& t, uint32_t place, double time, const uint8_t* bytes, uint32_t length) {
    const uint16_t channel = static_cast<uint16_t>(1u << (bytes[0] & 0x0F));
    Held held {};
    held.time   = time;
    held.stops  = t.stops[place].load(std::memory_order_acquire);
    held.sender = static_cast<uint8_t>(place);
    std::memcpy(held.bytes, bytes, length);
    held.length = static_cast<uint8_t>(length);
    for (ClockworkMidiOutlet* outlet : t.outlets) {
        if (outlet->group != t.senders[place].group) continue;
        if ((outlet->channels.load(std::memory_order_relaxed) & channel) && !outlet->push(held)) {
            outlet->dropped.fetch_add(1, std::memory_order_relaxed);
            t.dropped[place].fetch_add(1, std::memory_order_relaxed);
        }
        if (outlet->watched.load(std::memory_order_relaxed)) {
            if (outlet->seen.size() == kSeen) outlet->seen.erase(outlet->seen.begin());
            outlet->seen.push_back(held);
        }
    }
}

// The sender whose arena is `base`, under the table's lock: its place, or -1.
inline int senderOf(const Table& t, const void* base) {
    for (uint32_t i = 0; i < kSenders; ++i)
        if (t.senders[i].taken && t.senders[i].base == base) return static_cast<int>(i);
    return -1;
}

// A message a client has sent the engine whose arena is `base`
// (client_send_tap.h). Any thread but the audio thread's.
inline void sent(const void* base, const uint8_t* osc, uint32_t bytes) {
    Table& t = table();
    if (!osc || t.listening.load(std::memory_order_acquire) == 0) return;
    // Whether the message opens with `address`: all of one, with its NUL, or
    // the start of one.
    const auto opens = [osc, bytes](const char* address, size_t length) {
        return bytes >= length && std::memcmp(osc, address, length) == 0;
    };

    if (opens(CLOCKWORK_SYS("sched/flush"), sizeof(CLOCKWORK_SYS("sched/flush")))) {
        // Of the tag a scheduled send is held under: "default", which a flush
        // with no tag, or "", is of as well (clockwork_sched_flush_route).
        clockwork_host::OscReader r(osc, bytes);
        const char* tag = nullptr;
        if (!r.ok() || (r.peekType() != 0 && !r.readString(tag))) return;
        if (tag && *tag && std::strcmp(tag, "default") != 0) return;
        const std::lock_guard<std::mutex> lock(t.lock);
        senderStopped(senderOf(t, base));
        return;
    }

    if (!opens(CLOCKWORK_SYS("schedule"), sizeof(CLOCKWORK_SYS("schedule"))) && !opens(CLOCKWORK_SYS("midi/out/"), CLOCKWORK_SYS_LEN("midi/out/")))
        return;
    ClockworkMidiWireOut send {};
    // a channel message: not a system one, which has no channel to be an outlet's
    if (!clockwork_midi_wire_out_timed(osc, bytes, &send) || send.len < 2 || send.bytes[0] < 0x80 || send.bytes[0] >= 0xF0) return;
    const double time = send.when != 0 ? clockwork::Timetag::fromNtp(send.when).ntpSeconds() : 0.0;
    if (!(time >= 0.0 && time < 1.0e10)) return;

    const std::lock_guard<std::mutex> lock(t.lock);
    const int place = senderOf(t, base);
    if (place < 0) return;
    // For its host's port, or for every port: what the engine gives its host
    // (clockwork_host_midi_out_route).
    const Sender& sender = t.senders[static_cast<uint32_t>(place)];
    if (sender.port[0] == '\0' || (std::strcmp(send.port, "*") != 0 && std::strcmp(send.port, sender.port.data()) != 0)) return;
    // Every channel is the message on each of the 16.
    const uint32_t first = send.every_channel ? 0u : send.bytes[0] & 0x0Fu, last = send.every_channel ? 15u : first;
    for (uint32_t c = first; c <= last; ++c) {
        const uint8_t one[3] = { static_cast<uint8_t>((send.bytes[0] & 0xF0) | c), send.bytes[1], send.bytes[2] };
        hand(t, static_cast<uint32_t>(place), time, one, send.len);
    }
}

} // namespace clockwork::midi_outlet
