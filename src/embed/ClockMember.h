// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * ClockMember.h — how one member of a clock group keeps the group's clock.
 *
 * The members of a group keep one clock: a count of frames from an epoch. The
 * time of frame p is epoch + p / rate, and every member works it out from the
 * same epoch, the same rate and the same p, so it is the same number in each,
 * to the last bit. That is needed, not only neat: a guest that starts a sound
 * at the block holding its time starts it a block apart in two engines whose
 * times for a block boundary differ in the last bit of a double.
 *
 * A member is an engine (clockwork_embed.cpp) or has none
 * (clockwork_clock_member_join). The rules are the same for both, and are
 * here. What a member does when it is put on the count is its own: an engine
 * moves its blocks and takes the group's timeline, and a member with no
 * engine only counts from there.
 *
 * The first member to render starts the count, from its own origin. A member
 * that joins is given the group's epoch as its origin and the group's count as
 * its own, which takes knowing which of the host's cycles its render is in:
 *
 *   - With each render a member has a stamp: the host's time for it, or the
 *     monotonic clock as the render is called. The members rendered in one
 *     cycle have stamps close together, and a cycle's are a cycle's length
 *     from the next's.
 *   - The first member to render in a cycle begins it in the group
 *     (ClockGroup::begin): its stamp, and where its first frame is in the
 *     count.
 *   - A member that joins notes one render, which it sits out, and is placed
 *     at the next. By then the group holds a cycle begun since the one that
 *     was latest when it noted, unless nobody else is being rendered. That
 *     cycle is the noted render's or the placing render's, whichever was
 *     called nearer its stamp, and that is where the member is in the count.
 *
 * One render is not enough: a member called first in its cycle finds the
 * cycle before as the latest, and how long ago that was called says nothing
 * certain when a host's cycles come unevenly.
 *
 * A member joins again when the others have rendered cycles it was not asked
 * for. The audio thread's, all but starts().
 */
#pragma once

#include "embed/ClockGroup.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace clockwork {

class ClockMember {
public:
    using Block = ClockGroup::Block;

    // The origin a member counts from as it joins `group`, given the one it would count from alone. Where a count
    // is running at its rate that is the others' time, so its time only ever moves on from there, by however long
    // it was not rendered; it is put on their count exactly at its second render. Where none is, its own origin,
    // which the group notes: the count starts from the latest origin among its members. Not the audio thread's.
    static double starts(ClockGroup& group, double origin, double rate) {
        Block latest;
        if (group.latest(latest) && latest.rate == rate)
            return latest.epoch + static_cast<double>(latest.position + latest.frames) / latest.rate;
        group.attached(origin);
        return origin;
    }

    // The member's own count has started again (an engine built again at another rate): it finds its place in the
    // group's at its next renders.
    void restarted() { mJoining = Joining::Out; }

    // What a member does with a render.
    struct Turn {
        bool     renders = false;  // it is on the group's clock for this render. False: it sits the render out.
        bool     moved = false;    // its count is from `origin` now, the frames it has counted unchanged
        bool     placed = false;   // it is put on the group's count: this render's first frame is frame `at` of
                                   // the count from `origin`
        double   origin = 0.0;
        uint64_t at = 0;
    };

    // Before a render of `frames`, called at `stamp` on the host's clock. The member counts from `origin` at `rate`,
    // and this render's first frame is frame `served` of its count. `ran`: it has rendered on a clock already, so
    // its origin is no longer its to move.
    Turn before(ClockGroup& group, double stamp, double origin, double rate, uint64_t served, uint32_t frames, bool ran) {
        Turn turn;
        Block latest;
        // Cycles counted at another rate are no clock this member can keep: a host that changes its rate starts again.
        const bool running = group.latest(latest) && latest.rate == rate;

        if (mJoining == Joining::In) {
            // Another member has started the count again, or the others have rendered cycles this member was not
            // asked for, so its count is behind theirs.
            const bool left = running && (!latest.counts(origin, rate) || latest.position > served + frames + frames / 2u);
            if (!left) {
                beginCycle(group, stamp, origin, rate, served, frames);
                turn.renders = true;
                return turn;
            }
            mJoining = Joining::Out;
        }

        if (mJoining == Joining::Out) {
            if (!running) {
                // No clock is running at this rate. This member's count is the group's if it is the first to say
                // so; if another said so in this same cycle, its cycle is found at the next render. The count
                // starts from the latest origin among the members, so none of them goes back to join it.
                if (!ran && group.start() > origin) {
                    origin = group.start();
                    turn.moved = true;
                    turn.origin = origin;
                }
                Block other;
                const bool any = group.latest(other);
                if (!group.begin({ any ? other.index + 1 : 0, stamp, served, frames, origin, rate })) {
                    // Another member said so first, and its cycle is there at the next render. If it never is,
                    // the record is not one a member can start a count in (it is memory other processes can
                    // write): this member then renders on its own count and stops waiting.
                    if (++mRefused < kRefusedRenders) return turn;
                }
                mRefused = 0;
                mJoining = Joining::In;
                turn.renders = true;
                return turn;
            }
            mNoted = { stamp, frames, served, latest };
            mJoining = Joining::Noted;
            return turn;
        }

        // Noted. Where the noted render's first frame is in the group's count, and the cycle that says so:
        const Block was = mNoted.latest;
        Block by = was;
        uint64_t notedAt = 0;
        const bool begunSince = running && latest.index > was.index;
        if (begunSince) {
            // A cycle has been begun since. It is the noted render's or this one's: whichever was called nearer to it.
            by = latest;
            const bool noteds = std::abs(mNoted.stamp - latest.stamp) <= std::abs(stamp - latest.stamp);
            notedAt = noteds || latest.position < mNoted.frames ? latest.position : latest.position - mNoted.frames;
        } else {
            // None has: the others are not being rendered. The noted render was in the latest cycle if it was
            // called straight after it began, and otherwise as many cycles on as the host's clock says.
            const double since = mNoted.stamp - was.stamp;
            const double cycles = since < 0.25 * was.seconds() ? 0.0 : std::max(1.0, std::round(since / was.seconds()));
            notedAt = was.position + static_cast<uint64_t>(cycles) * was.frames;
        }
        uint64_t at = notedAt + (served - mNoted.served);   // this render's first frame
        if (!begunSince && !group.begin({ was.index + 1, stamp, at, frames, was.epoch, rate })) {
            // Another member began the next cycle as this one was about to: this render is in it.
            if (group.latest(latest) && latest.rate == rate && latest.index > was.index) {
                by = latest;
                at = latest.position;
            }
        }
        mJoining = Joining::In;
        beginCycle(group, stamp, by.epoch, rate, at, frames);
        turn.renders = true;
        turn.placed = true;
        turn.origin = by.epoch;
        turn.at = at;
        return turn;
    }

private:
    // The renders a member sits out, waiting for the count another member has said it is starting, before it
    // renders on its own.
    static constexpr uint32_t kRefusedRenders = 4;

    // Begin, in the group, the cycle whose first frame is `position` of the count from `origin`, unless a member has.
    static void beginCycle(ClockGroup& group, double stamp, double origin, double rate, uint64_t position, uint32_t frames) {
        Block latest;
        const bool any = group.latest(latest);
        if (any && latest.counts(origin, rate) && position < latest.position + (latest.frames + 1u) / 2u) return;
        group.begin({ any ? latest.index + 1 : 0, stamp, position, frames, origin, rate });
    }

    enum class Joining {
        Out,     // not on the group's clock: its own origin, or a count the others have got ahead of
        Noted,   // it has noted a render, which it sat out, and is placed at the next
        In       // on the group's clock
    } mJoining = Joining::Out;
    uint32_t mRefused = 0;   // renders in a row at which it could not start the group's count
    struct Noted {
        double   stamp = 0.0;   // the host's clock at the noted render
        uint32_t frames = 0;    // the render's length
        uint64_t served = 0;    // the member's own count at its first frame
        Block    latest;        // the latest cycle begun, as it was then
    } mNoted;
};

} // namespace clockwork
