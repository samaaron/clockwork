// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//
// Tests of clockwork::sandbox::Queue (src/sandbox/sandbox_queue.h). Several threads share its buffer, so the
// tests check the messages it returns and also that put() never writes past the end of the buffer. Run them under
// AddressSanitizer to catch an out-of-bounds write.
#include <catch2/catch_test_macros.hpp>

#include "sandbox_queue.h"

#include <cstdint>
#include <vector>

using clockwork::sandbox::Queue;
using clockwork::sandbox::Queued;

namespace {

// Fills message number `n` with `length` bytes. Byte i is (n + i) & 0xFF, so whole() can check the contents.
void fill(std::vector<uint8_t>& bytes, uint32_t n, uint32_t length) {
    for (uint32_t i = 0; i < length; ++i) bytes[i] = static_cast<uint8_t>(n + i);
}
bool whole(const Queued& m, uint32_t n) {
    if (m.token != n || m.sequence != n) return false;
    for (uint32_t i = 0; i < m.length; ++i)
        if (m.bytes[i] != static_cast<uint8_t>(n + i)) return false;
    return true;
}

}  // namespace

TEST_CASE("sandbox queue: messages of 0 to 300 bytes are returned intact and in order across thousands of wraps", "[sandbox]") {
    Queue q(1u << 12);   // 4 KB, so the head wraps often and at every offset
    std::vector<uint8_t> bytes(q.max());
    uint32_t put = 0, taken = 0, seed = 12345;
    const auto next = [&seed] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
    bool ok = true;
    for (uint32_t round = 0; round < 200000 && ok; ++round) {
        for (uint32_t k = next() % 4; k > 0; --k) {
            const uint32_t length = next() % 301;
            fill(bytes, put, length);
            if (q.put(bytes.data(), length, put)) ++put;
        }
        if (next() % 2) {
            Queued m;
            while (next() % 3 && q.peek(m)) {
                ok = ok && whole(m, taken);
                q.drop();
                ++taken;
            }
        } else {
            Queued m[8];
            const uint32_t n = q.take(m, 8);
            for (uint32_t k = 0; k < n; ++k) ok = ok && whole(m[k], taken++);
            q.done();
        }
    }
    CHECK(ok);
    CHECK(taken > 100000u);
}

TEST_CASE("sandbox queue: max() bytes fit an empty queue at any head offset, and max() + 1 is rejected", "[sandbox]") {
    Queue q(1u << 10);
    std::vector<uint8_t> bytes(q.max() + 1);
    Queued m;
    for (uint32_t start = 0; start < 200; ++start) {
        // Advance the head with a short message, then put a message of max() bytes.
        fill(bytes, 0, 1 + start % 40);
        REQUIRE(q.put(bytes.data(), 1 + start % 40, 0));
        REQUIRE(q.peek(m));
        q.drop();
        fill(bytes, 0, q.max());
        REQUIRE(q.fits(q.max()));
        REQUIRE(q.put(bytes.data(), q.max(), 0));
        REQUIRE(q.peek(m));
        CHECK(m.length == q.max());
        q.drop();
    }
    CHECK_FALSE(q.fits(q.max() + 1));
    CHECK_FALSE(q.put(bytes.data(), q.max() + 1, 0));
}
