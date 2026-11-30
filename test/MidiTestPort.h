// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * MidiTestPort.h — a MIDI destination of the test's own, so a case can check
 * what reaches a real MIDI port, not only what a sink accepted.
 *
 * macOS: a CoreMIDI virtual destination. Linux: an ALSA sequencer port that
 * accepts writes. Either is listed among the machine's MIDI outputs, and
 * handle() is the name Clockwork's MIDI layer gives it: midir's port name
 * (a CoreMIDI display name; "client:port id:id" for ALSA), normalised as
 * rust/clockwork-osc/src/normalize.rs does. That is the name a sink opens.
 *
 * Where the platform has no MIDI service, available() is false and why() says
 * why, and a case SKIPs with it: a container with no /dev/snd/seq, a GitHub
 * macOS runner (no MIDI server: MIDIClientCreate answers -304), Windows (no
 * virtual ports without a driver), or a GitHub Linux runner (its Azure
 * kernel has no snd-seq module). A case must not pass there; until 29 Nov
 * 2026 one did, warning, on every machine including ones with MIDI. CI runs
 * these cases in a VM with Ubuntu's generic kernel (scripts/ci-midi-vm.sh).
 */
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <CoreMIDI/CoreMIDI.h>
#elif defined(__linux__)
#include <alsa/asoundlib.h>
#endif

namespace midi_test {

// The name Clockwork's MIDI layer gives a port: lowercase, and '_' for each
// character an OSC address cannot carry (rust/clockwork-osc/src/normalize.rs).
inline std::string handleOf(const std::string& raw) {
    static const std::string kUnsafe(" #*,/?[]{}:\0", 12);
    std::string out;
    for (char c : raw) {
        if (kUnsafe.find(c) != std::string::npos) c = '_';
        out += static_cast<char>((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
    }
    return out;
}

class MidiTestPort {
public:
    explicit MidiTestPort(const std::string& name) { open(name); }
    ~MidiTestPort() { close(); }
    MidiTestPort(const MidiTestPort&) = delete;
    MidiTestPort& operator=(const MidiTestPort&) = delete;

    bool available() const { return mAvailable; }
    const std::string& why() const { return mWhy; }
    const std::string& handle() const { return mHandle; }

    // Every byte the port has received so far, in order.
    std::vector<uint8_t> received() {
        std::lock_guard<std::mutex> lock(mMutex);
        return mBytes;
    }

    // Waits until `done` is true of the bytes received so far, or `limit`
    // passes. The limit is only a guard against a hang: the wait ends when the
    // bytes arrive. `done` is called under the port's lock with the bytes
    // themselves, not a copy, so it must be quick and must not call into the
    // port. (Copying them on every poll also made GCC 15 at -O3 report a
    // -Wfree-nonheap-object false positive on the copy's destructor.)
    template <typename Done>
    bool waitFor(Done done, std::chrono::milliseconds limit = std::chrono::seconds(30)) {
        const auto until = std::chrono::steady_clock::now() + limit;
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(mMutex);
                if (done(static_cast<const std::vector<uint8_t>&>(mBytes))) return true;
            }
            if (std::chrono::steady_clock::now() >= until) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

private:
    void add(const uint8_t* bytes, std::size_t n) {
        std::lock_guard<std::mutex> lock(mMutex);
        mBytes.insert(mBytes.end(), bytes, bytes + n);
    }

    std::mutex           mMutex;
    std::vector<uint8_t> mBytes;
    bool                 mAvailable = false;
    std::string          mWhy;
    std::string          mHandle;

#if defined(__APPLE__)
    MIDIClientRef   mClient = 0;
    MIDIEndpointRef mDest   = 0;

    void open(const std::string& name) {
        CFStringRef cfName = CFStringCreateWithCString(nullptr, name.c_str(), kCFStringEncodingUTF8);
        const OSStatus created = MIDIClientCreate(cfName, nullptr, nullptr, &mClient);
        if (created != noErr) {
            mWhy = "MIDIClientCreate answered " + std::to_string(created) + " (no MIDI server here)";
            CFRelease(cfName);
            return;
        }
        const OSStatus dest = MIDIDestinationCreate(mClient, cfName, &MidiTestPort::onRead, this, &mDest);
        CFRelease(cfName);
        if (dest != noErr) {
            mWhy = "MIDIDestinationCreate answered " + std::to_string(dest);
            return;
        }
        CFStringRef shown = nullptr;
        if (MIDIObjectGetStringProperty(mDest, kMIDIPropertyDisplayName, &shown) != noErr || !shown) {
            mWhy = "the destination has no display name";
            return;
        }
        char buf[256] = {};
        CFStringGetCString(shown, buf, sizeof buf, kCFStringEncodingUTF8);
        CFRelease(shown);
        mHandle = handleOf(buf);
        mAvailable = true;
    }
    void close() {
        if (mDest) MIDIEndpointDispose(mDest);
        if (mClient) MIDIClientDispose(mClient);
    }
    static void onRead(const MIDIPacketList* list, void* self, void*) {
        auto* me = static_cast<MidiTestPort*>(self);
        const MIDIPacket* p = &list->packet[0];
        for (UInt32 i = 0; i < list->numPackets; ++i) {
            me->add(p->data, p->length);
            p = MIDIPacketNext(p);
        }
    }

#elif defined(__linux__)
    snd_seq_t*         mSeq     = nullptr;
    snd_midi_event_t*  mDecoder = nullptr;
    std::atomic<bool>  mStop{false};
    std::thread        mReader;

    void open(const std::string& name) {
        const int opened = snd_seq_open(&mSeq, "default", SND_SEQ_OPEN_INPUT, SND_SEQ_NONBLOCK);
        if (opened < 0) {
            mSeq = nullptr;
            mWhy = std::string("no ALSA sequencer (") + snd_strerror(opened) + "): load snd-seq, and be in the audio group";
            return;
        }
        snd_seq_set_client_name(mSeq, name.c_str());
        const int port = snd_seq_create_simple_port(mSeq, name.c_str(),
                                                    SND_SEQ_PORT_CAP_WRITE | SND_SEQ_PORT_CAP_SUBS_WRITE,
                                                    SND_SEQ_PORT_TYPE_MIDI_GENERIC | SND_SEQ_PORT_TYPE_APPLICATION);
        if (port < 0) {
            mWhy = std::string("snd_seq_create_simple_port: ") + snd_strerror(port);
            return;
        }
        if (snd_midi_event_new(64, &mDecoder) < 0) {
            mWhy = "snd_midi_event_new failed";
            return;
        }
        snd_midi_event_no_status(mDecoder, 1);   // every message whole, running status off
        // midir's name for it: "<client name>:<port name> <client>:<port>".
        mHandle = handleOf(name + ":" + name + " " + std::to_string(snd_seq_client_id(mSeq)) + ":" + std::to_string(port));
        mReader = std::thread([this] { read(); });
        mAvailable = true;
    }
    void read() {
        while (!mStop.load(std::memory_order_relaxed)) {
            snd_seq_event_t* ev = nullptr;
            const int got = snd_seq_event_input(mSeq, &ev);
            if (got < 0 || !ev) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            uint8_t bytes[64];
            const long n = snd_midi_event_decode(mDecoder, bytes, sizeof bytes, ev);
            if (n > 0) add(bytes, static_cast<std::size_t>(n));
        }
    }
    void close() {
        mStop.store(true, std::memory_order_relaxed);
        if (mReader.joinable()) mReader.join();
        if (mDecoder) snd_midi_event_free(mDecoder);
        if (mSeq) snd_seq_close(mSeq);
    }

#else
    void open(const std::string&) { mWhy = "no virtual MIDI ports on this platform without a driver"; }
    void close() {}
#endif
};

} // namespace midi_test
