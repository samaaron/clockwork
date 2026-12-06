// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//
// A byte queue for messages between host threads and the one thread that is
// running module code (sandbox_core.h). The buffer is host memory, not module
// memory.
//
// Each message is stored whole behind a 32-byte header in a circular buffer.
// put() can be called from any thread: producers serialise on a spin lock
// held for one memcpy. A queue the audio thread writes (ClockworkCore::out)
// has no other producer, so the audio thread never waits for the lock. One
// thread consumes. Messages returned by take() and peek() stay in the buffer
// until the next take(), done() or drop(), so the consumer can use the
// returned pointers without copying.
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>

namespace clockwork::sandbox {

struct Queued {
    const uint8_t* bytes;
    uint32_t length;
    uint32_t token;
    uint32_t sequence;   // index of this message in the queue, counting from 0
    uint64_t ntp;        // the time put() was given with it: the engine's time when it wrote a reply
};

class Queue {
public:
    // `capacity` is in bytes and must be a power of two. The longest message is max() bytes.
    explicit Queue(uint32_t capacity)
        : mCapacity(capacity), mMask(capacity - 1), mBuffer(new uint8_t[capacity]()) {}

    // Longest message put() accepts. A message this long always fits an empty queue, whatever the head offset.
    uint32_t max() const { return mCapacity / 2 - kHeader; }
    uint32_t capacity() const { return mCapacity; }

    // Any thread. Returns false if the queue has no room now, or if `length` is over max().
    bool put(const uint8_t* bytes, uint32_t length, uint32_t token, uint64_t ntp = 0) {
        if (length > max()) return false;
        const uint32_t need = kHeader + pad(length);
        lock();
        uint64_t head = mHead.load(std::memory_order_relaxed);
        const uint64_t tail = mTail.load(std::memory_order_acquire);
        uint32_t at = static_cast<uint32_t>(head) & mMask;
        // Messages never wrap. If this one would cross the end of the buffer, write a skip header and start at 0.
        const uint32_t skip = at + need > mCapacity ? mCapacity - at : 0;
        if (head + skip + need - tail > mCapacity) {
            unlock();
            return false;
        }
        if (skip) {
            const Header gap { kSkip, 0, 0, 0, 0, 0 };
            std::memcpy(&mBuffer[at], &gap, sizeof gap);
            head += skip;
            at = 0;
        }
        const Header h { length, token, mSequence++, 0, ntp, 0 };
        std::memcpy(&mBuffer[at], &h, sizeof h);
        if (length) std::memcpy(&mBuffer[at + kHeader], bytes, length);
        mHead.store(head + need, std::memory_order_release);
        unlock();
        return true;
    }

    // Returns whether put() of `length` bytes would succeed now. Any thread. With several producers the result
    // can be out of date by the time put() is called.
    bool fits(uint32_t length) {
        if (length > max()) return false;
        const uint32_t need = kHeader + pad(length);
        lock();
        const uint64_t head = mHead.load(std::memory_order_relaxed);
        const uint32_t at = static_cast<uint32_t>(head) & mMask;
        const uint32_t skip = at + need > mCapacity ? mCapacity - at : 0;
        const bool room = head + skip + need - mTail.load(std::memory_order_acquire) <= mCapacity;
        unlock();
        return room;
    }

    // Consumer thread. Returns up to `max` messages, oldest first. They stay valid until the next take() or done().
    uint32_t take(Queued* out, uint32_t max) {
        done();
        const uint64_t head = mHead.load(std::memory_order_acquire);
        uint32_t n = 0;
        while (n < max && mRead != head) {
            const uint32_t at = static_cast<uint32_t>(mRead) & mMask;
            Header h;
            std::memcpy(&h, &mBuffer[at], sizeof h);
            if (h.length == kSkip) {
                mRead += mCapacity - at;
                continue;
            }
            out[n++] = Queued { &mBuffer[at + kHeader], h.length, h.token, h.sequence, h.ntp };
            mRead += kHeader + pad(h.length);
        }
        return n;
    }

    // Consumer thread. Frees the space of every message take() has returned.
    void done() { mTail.store(mRead, std::memory_order_release); }

    // Consumer thread. Returns the oldest message without removing it; drop() removes it. Use this when a message
    // may have to stay queued (clockwork_tick() leaves a message in `in` when the module's ring is full).
    bool peek(Queued& out) {
        const uint64_t head = mHead.load(std::memory_order_acquire);
        while (mRead != head) {
            const uint32_t at = static_cast<uint32_t>(mRead) & mMask;
            Header h;
            std::memcpy(&h, &mBuffer[at], sizeof h);
            if (h.length == kSkip) {
                mRead += mCapacity - at;
                continue;
            }
            out = Queued { &mBuffer[at + kHeader], h.length, h.token, h.sequence, h.ntp };
            return true;
        }
        return false;
    }
    // Removes the message that peek() returned.
    void drop() {
        Header h;
        std::memcpy(&h, &mBuffer[static_cast<uint32_t>(mRead) & mMask], sizeof h);
        mRead += kHeader + pad(h.length);
        done();
    }

private:
    struct Header { uint32_t length, token, sequence, pad; uint64_t ntp, spare; };
    static constexpr uint32_t kHeader = sizeof(Header);
    static_assert((kHeader & (kHeader - 1u)) == 0u, "pad() rounds to the header's size, a power of two");
    static constexpr uint32_t kSkip = 0xFFFFFFFFu;
    // Message bytes are padded to a multiple of the header size. Every message then starts on a 32-byte boundary,
    // so the space left before the end of the buffer is always big enough for the skip header.
    static constexpr uint32_t pad(uint32_t length) { return (length + kHeader - 1u) & ~(kHeader - 1u); }

    void lock() { while (mLock.test_and_set(std::memory_order_acquire)) {} }
    void unlock() { mLock.clear(std::memory_order_release); }

    const uint32_t mCapacity, mMask;
    std::unique_ptr<uint8_t[]> mBuffer;
    std::atomic<uint64_t> mHead { 0 };   // write offset; producers advance it under mLock
    std::atomic<uint64_t> mTail { 0 };   // offset of the oldest byte still in use; the consumer advances it
    uint64_t mRead = 0;                  // offset of the next message to return; consumer only
    uint32_t mSequence = 0;              // protected by mLock
    std::atomic_flag mLock = ATOMIC_FLAG_INIT;
};

}  // namespace clockwork::sandbox
