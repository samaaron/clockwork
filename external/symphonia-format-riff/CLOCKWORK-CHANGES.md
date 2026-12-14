# symphonia-format-riff 0.6.1, as clockwork carries it

The crates.io package of `symphonia-format-riff` 0.6.1 (upstream
<https://github.com/pdeljanov/Symphonia>, tag `v0.6.1`, commit
`ee35874b571a35a9a6e15d3bc9a3aaf8f11fbeee`), byte for byte, with one change.
It replaces the crates.io crate through `[patch.crates-io]` in
`rust/Cargo.toml` and `rust/fuzz/Cargo.toml`. Delete this directory and its
two patch table lines once upstream releases the fix.

## The change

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

## Who gets the change

A build of the `rust/` workspace (the CMake build and every CI job) and of
the fuzz workspace. Cargo applies `[patch]` only from the top-level workspace,
so a Rust program that takes clockwork's crates as dependencies of its own
(`CLOCKWORK_RUST=OFF`, `rust/clockwork-sys`) needs the same patch table in its
own `Cargo.toml`.
