// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * test_clock_snapshot.cpp — /clockwork/clock/state/get on the native engine.
 *
 * The whole clock in one reply, answered on the audio thread from the mirror
 * the engine publishes (clockwork_sys.h). The web answers it the same way
 * (test_dsp_boundary.cpp); natively the verb must not go to the control
 * thread's clock handler, which does not know it and would report it
 * unsupported.
 */
#include <catch2/catch_test_macros.hpp>

#include "EngineFixture.h"
#include "OscTestUtils.h"
#include "clockwork_prefix.h"

TEST_CASE("clock/state/get is answered natively, as on the web", "[clock][control]") {
    EngineFixture fx;

    fx.send(osc_test::message(CLOCKWORK_SYS("clock/tempo/get"), 4241));
    OscReply tempo;
    REQUIRE(fx.waitForReply(CLOCKWORK_SYS("clock/tempo.reply"), tempo));

    fx.send(osc_test::message(CLOCKWORK_SYS("clock/state/get"), 4242));
    OscReply state;
    INFO(fx.repliesDump());
    REQUIRE(fx.waitForReply(CLOCKWORK_SYS("clock/state.reply"), state));

    const auto p = state.parsed();
    REQUIRE(p.argCount() == 8);
    CHECK(p.argDouble(0) == tempo.parsed().argDouble(0));   // bpm, as the clock says
    CHECK(p.argInt(5) > 0);                                  // meter_num
    CHECK(p.argInt(6) > 0);                                  // meter_den
    CHECK(lastInt(state) == 4242);                           // the caller's token
}

TEST_CASE("clock/settled/wait is answered natively, on the audio thread, as on every host", "[clock][control][settled]") {
    // The wait for the clock to settle (clockwork_sys.h, clockwork_clock_settled_route) is answered where the clock
    // is kept. Natively the rest of /clockwork/clock/ goes to the control thread's clock handler, which does not
    // know the verb and would report it unsupported. The clock here freewheels, reading no wall, so it is settled
    // on the block of its anchor, by nothing, in no blocks: the holding of an ask through a settle is the same
    // code on every host, and is tested where the blocks are counted (test_dsp_boundary.cpp).
    auto cfg = EngineFixture::defaultConfig();
    cfg.manualAudioPump = true;
    cfg.freewheelClock  = true;
    EngineFixture fx(cfg);

    fx.send(osc_test::message(CLOCKWORK_SYS("clock/settled/wait"), 77));
    OscReply settled;
    INFO(fx.repliesDump());
    REQUIRE(fx.waitForReply(CLOCKWORK_SYS("clock/settled/wait.reply"), settled));

    const auto p = settled.parsed();
    REQUIRE(p.argCount() == 3);
    CHECK(p.argInt(0) == 77);   // the asker's id
    CHECK(p.argInt(1) == 0);    // moved by nothing
    CHECK(p.argInt(2) == 0);    // in no blocks
}
