# symphonia-format-riff 0.6.1, as clockwork carries it

The crates.io package of `symphonia-format-riff` 0.6.1 (upstream
<https://github.com/pdeljanov/Symphonia>, tag `v0.6.1`, commit
`ee35874b571a35a9a6e15d3bc9a3aaf8f11fbeee`), byte for byte, with two changes.
It replaces the crates.io crate through `[patch.crates-io]` in
`rust/Cargo.toml` and `rust/fuzz/Cargo.toml`. Delete this directory and its
two patch table lines once upstream releases both fixes.

## Chunks are read from where the last one ends

`src/common.rs`, `ChunksReader`: the next chunk header is read from where
the last chunk ends, not from wherever that chunk's parser stopped.

`ChunksReader` walks a RIFF or FORM file's chunks by counting: it adds each
chunk's claimed length to `consumed` and reads the next header from the
stream as it stands. That holds only if every parser reads exactly its
chunk's length, and several do not:

- `ListChunk::skip` and `read_info_chunk` end with `finish`, which read the
  pad byte after a list of odd length. The parent `ChunksReader` reads that
  pad byte again in `next`, so the parent's next header was read one byte
  late. A WAV with an odd-length `LIST` (an `adtl` list of cue labels, say)
  before its `data` chunk did not open.
- The WAVE fmt readers for `WAVE_FORMAT_EXTENSIBLE` read 40 bytes of a fmt
  chunk that may be longer. The ADPCM, A-law and mu-law readers read 18 bytes
  and then however many the chunk's own `extra_size` field says, whatever
  the chunk's length. The AIFF COMM, MARK and ID3 parsers do not look at
  the length at all.

Either way the walk's next header comes from inside a chunk: the unread end
of a fmt chunk, or the samples. A `fmt ` chunk found there is parsed like
the real one, and one declaring tens of thousands of channels overflows the
16-bit `num_channels * (bits_per_sample / 8)` in `read_pcm_fmt`: a panic
where overflow checks are on (a debug build, the fuzzer), a wrapped value
and then a refused file where they are off. It also gets past whatever a
caller checked in the real fmt chunk, which is how it reached symphonia
past clockwork's own check of the channel count
(`rust/clockwork-audio-decode/src/container.rs`).

Now `next` records where each chunk it returns ends, and before reading the
next header, or in `finish`, moves there: what a parser left unread is
skipped, and a parser that read past its chunk's end refuses the file.
`finish` no longer reads a pad byte; the parent's `next` already does.

Found by clockwork's `audio_decode` fuzz target in the nightly run of
2026-12-14 (GitHub run 49309090608). The inputs are
`rust/clockwork-audio-decode/corpus/regressions/crash-cf45d08b0ed672648cdf245b42843ba83a619a20`
(an odd-length `LIST`, then a `fmt ` in the samples) and
`crash-b4ff93af4cb63774e5c50def8f14cfc6606bf4dc` beside it (a `fmt ` in the
unread end of an extensible fmt chunk, made by hand). Tests in
`rust/clockwork-audio-decode/src/lib.rs` decode both kinds of file, with an
odd-length list and with a long extensible fmt.

## A channel mask with no room for the channels is refused

`src/wave/chunks.rs`, `fix_wave_channel_mask`: a file whose channel mask
cannot be completed is refused, instead of overflowing a 32-bit shift.

A `WAVE_FORMAT_EXTENSIBLE` fmt chunk has a 32-bit mask with a bit for each
channel's speaker position. Where the mask has fewer bits set than there are
channels, the function sets the missing ones above the highest bit set, with
`((1 << missing) - 1) << shift`. Both shifts could overflow:

- With 32 or more bits missing, the first did. That is a panic where overflow
  checks are on. Where they are off the shift is by the count modulo 32, so
  with an empty mask a file of 33 to 50 channels was read as one of 1 to 18:
  a 40-channel file came out as 8 channels, five times as long, with its
  channels run together.
- With the top bit of the mask set, `shift` is 32 and the second did: a panic,
  or a mask that the next check refuses.

The function now returns `None` when the missing bits do not fit in the 32,
and the caller refuses the file, as it already did for a mask with a bit that
no speaker position has. Every mask it completed correctly before, it still
completes the same way.

Found by the `audio_decode` fuzz target in the nightly run of 2026-12-15
(GitHub run 49629663560). The inputs in
`rust/clockwork-audio-decode/corpus/regressions/` were made by hand:
`crash-17ef03db5456cf83e2788a3deae9dd41362c979d` (40 channels, empty mask)
and `crash-8a4c98bc0c35ae07fbf2303bf81ba29ed88ba199` (2 channels, only the
top bit set). Tests in `rust/clockwork-audio-decode/src/lib.rs` read files of
1 to 18 channels and refuse 19 to 70.

## Who gets the changes

A build of the `rust/` workspace (the CMake build and every CI job) and of
the fuzz workspace. Cargo applies `[patch]` only from the top-level workspace,
so a Rust program that takes clockwork's crates as dependencies of its own
(`CLOCKWORK_RUST=OFF`, `rust/clockwork-sys`) needs the same patch table in its
own `Cargo.toml`.
