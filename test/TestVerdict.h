/*
 * A failure the test binary reports that no assertion can.
 *
 * Catch2's assertions belong to a running case. A check made when a case has
 * ended (a listener's testCaseEnded) cannot use one, so it says what it found
 * on stderr and counts it here, and main() (test_main.cpp) exits non-zero
 * when the count is not 0. ctest runs each case in its own process, so there
 * the case that was at fault is the one that fails.
 */
#pragma once

namespace test_verdict {

// The failures found outside any case, in this process.
inline int& failuresOutsideCases() {
    static int count = 0;
    return count;
}

} // namespace test_verdict
