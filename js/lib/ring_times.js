// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * ring_times.js — when the engine took a message off its in ring, and when it wrote one to its RT out ring.
 *
 * The engine keeps records in two regions of its arena (src/shared_memory.h, RingTimeRecord). A block that takes
 * messages off the in ring writes one arrival: the sequence number of the last message it took, and the block's
 * time on the engine's clock, which a bundle's time tag is held against. A block that writes messages to the RT out
 * ring writes one departure: the sequence number of the last message it wrote, and the block's time. So a message's
 * block is the oldest record whose sequence number is at or after the message's. For a message sent to the engine,
 * a bundle's time tag less that time is how far ahead of its time the engine had it, to the block. For a reply, it
 * is when the guest wrote it.
 *
 * A region is a 16-byte header (the count of records written, a u64, then the capacity) and 16-byte records
 * (sequence, a spare word, the time as NTP 32.32). Record i is in slot i % capacity, so the newest `capacity` are
 * kept. Each region's place and sizes come from the arena's table (arena.js: IN_ARRIVALS_START or
 * OUT_DEPARTURES_START, and the three geometry numbers).
 */

/** Whether sequence number `a` comes after `b`. They are 32 bits and wrap. */
export function sequenceAfter(a, b) {
  return ((a - b) | 0) > 0;
}

/**
 * A reader over the region at `byteOffset` in `buffer`: the arena's memory, or a block that holds a copy of the
 * arena's state.
 * @returns {{ timeOf(sequence: number): number|null, newest(): number|null }}
 *   timeOf: the time (NTP seconds) of the block that took, or wrote, the message with this sequence number. null
 *   when no block has yet, and when the record that would show which block did has been written over.
 *   newest: the sequence number of the last message recorded, or null when none has been.
 */
export function ringTimesReader(buffer, byteOffset, { capacity, recordBytes, headerBytes }) {
  const words = new Uint32Array(buffer, byteOffset, (headerBytes + capacity * recordBytes) >> 2);
  const count = () => Atomics.load(words, 0) + Atomics.load(words, 1) * 4294967296;
  const slot = (i) => (headerBytes + (i % capacity) * recordBytes) >> 2;
  const sequenceOf = (i) => Atomics.load(words, slot(i));
  // NTP 32.32, little-endian: the fraction is the low word, the seconds the high one
  const timeOfRecord = (i) => Atomics.load(words, slot(i) + 3) + Atomics.load(words, slot(i) + 2) / 4294967296;
  return {
    timeOf(sequence) {
      const written = count();
      const oldest = Math.max(0, written - capacity);
      // From the newest record back to the oldest one at or after the message.
      let took = -1;
      for (let i = written - 1; i >= oldest && !sequenceAfter(sequence, sequenceOf(i)); i--) took = i;
      if (took < 0) return null;   // after the newest record: not taken yet
      // The oldest record kept tells only of the last message its block took, unless it is the first one written:
      // an earlier block, whose record is gone, may have taken any message before that one.
      if (took === oldest && oldest > 0 && sequenceOf(took) !== sequence >>> 0) return null;
      return timeOfRecord(took);
    },
    newest() {
      const written = count();
      return written ? sequenceOf(written - 1) : null;
    },
  };
}
