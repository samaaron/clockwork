// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
/*
 * arrivals.js — when the engine took a message off its in ring.
 *
 * The engine keeps records in its arena (the in-arrivals region; src/shared_memory.h, InArrival). A block that
 * takes messages off the in ring writes one: the sequence number of the last message it took, and the block's time
 * on the engine's clock, which a bundle's time tag is held against. So a message was taken by the oldest record
 * whose sequence number is at or after the message's, and a bundle's time tag less that record's time is how far
 * ahead of its time the engine had it, to the block.
 *
 * The region is a 16-byte header (the count of records written, a u64, then the capacity) and 16-byte records
 * (sequence, a spare word, the time as NTP 32.32). Record i is in slot i % capacity, so the newest `capacity` are
 * kept. Each region's place and sizes come from the arena's table (arena.js: IN_ARRIVALS_START and the three
 * geometry numbers).
 */

/** Whether sequence number `a` comes after `b`. They are 32 bits and wrap. */
export function sequenceAfter(a, b) {
  return ((a - b) | 0) > 0;
}

/**
 * A reader over the region at `byteOffset` in `buffer`: the arena's memory, or a block that holds a copy of the
 * arena's state.
 * @returns {{ timeOf(sequence: number): number|null, newest(): number|null }}
 *   timeOf: the time (NTP seconds) of the block that took the message with this sequence number. null when no
 *   block has taken it yet, and when the record that would show which block took it has been written over.
 *   newest: the sequence number of the last message the engine has taken, or null when it has taken none.
 */
export function arrivalsReader(buffer, byteOffset, { capacity, recordBytes, headerBytes }) {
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
