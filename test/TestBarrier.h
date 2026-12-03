// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
#pragma once

#include <condition_variable>
#include <cstddef>
#include <mutex>

namespace test_barrier {

// A barrier whose ordering ThreadSanitizer sees. libc++'s std::barrier runs
// its arrival tree inside libc++.dylib, which no sanitizer build instruments,
// so what it orders reads as a race; a mutex and a condition variable are
// intercepted wherever they are.
class Barrier {
public:
    explicit Barrier(size_t parties) : parties_(parties) {}
    void arrive_and_wait() {
        std::unique_lock<std::mutex> lk(m_);
        const size_t phase = phase_;
        if (++arrived_ == parties_) {
            arrived_ = 0;
            ++phase_;
            cv_.notify_all();
            return;
        }
        cv_.wait(lk, [&] { return phase_ != phase; });
    }
    // Arrive for this phase and leave: one party fewer from the next.
    void arrive_and_drop() {
        const std::lock_guard<std::mutex> lk(m_);
        --parties_;
        if (arrived_ == parties_) {
            arrived_ = 0;
            ++phase_;
            cv_.notify_all();
        }
    }
private:
    std::mutex m_;
    std::condition_variable cv_;
    size_t parties_;
    size_t arrived_ = 0;
    size_t phase_ = 0;
};

} // namespace test_barrier
