// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//! The decoders behind `clockwork_audio_file.h`.
//!
//! A sample file comes from a user, from the web or from someone else's
//! project: it is the widest door clockwork has to untrusted bytes. This
//! crate answers it in Rust, with symphonia doing the decoding and this code
//! doing what a decoder cannot: deciding what a file is, holding its output
//! to a limit, and refusing what a header claims when the file cannot back it
//! up.
//!
//! What comes out is interleaved 32-bit float, however the file stored its
//! samples, handed to an [`Output`] a frame block at a time so the buffer
//! grows with what the file yields and never with what it says.
//!
//! `ffi.rs` is the C ABI, `cpp/clockwork_audio_decode.h`; `container.rs`
//! reads the uncompressed containers by hand.

pub mod container;
pub mod ffi;

/// What the fuzzer does to a file's bytes, as a function: probe, decode under
/// a limit a fuzzer's machine can hold, and touch the last sample so a short
/// buffer shows up. rust/fuzz's `audio_decode` target calls this under
/// libFuzzer; the corpus test below calls it over corpus/ on every push.
pub fn exercise(data: &[u8]) {
    let _ = probe(data);
    let mut out: Vec<f32> = Vec::new();
    if let Ok(info) = decode(data, 64 * 1024 * 1024, &mut out) {
        let samples = info.frames * u64::from(info.channels);
        assert_eq!(out.len() as u64, samples);
        if let Some(last) = out.last() {
            std::hint::black_box(*last);
        }
    }
}

use std::io::Cursor;

use symphonia::core::audio::sample::SampleFormat;
use symphonia::core::codecs::audio::well_known::*;
use symphonia::core::codecs::audio::{AudioCodecId, AudioCodecParameters, AudioDecoderOptions};
use symphonia::core::codecs::CodecParameters;
use symphonia::core::errors::Error;
use symphonia::core::formats::probe::{Hint, Probe};
use symphonia::core::formats::{FormatOptions, FormatReader, TrackType};
use symphonia::core::io::{MediaSource, MediaSourceStream, MediaSourceStreamOptions};
use symphonia::core::meta::MetadataOptions;
use symphonia::default::formats::{AiffReader, FlacReader, MpaReader, OggReader, WavReader};

/// The container, with the values of `ClockworkAudioFormat`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
pub enum Format {
    Unknown = 0,
    Wav = 1,
    Aiff = 2,
    Flac = 3,
    W64 = 4,
    Rf64 = 5,
    Ogg = 6,
    Mp3 = 7,
}

/// How samples sat in the file, with the values of `ClockworkAudioEncoding`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
pub enum Encoding {
    Unknown = 0,
    PcmS16 = 1,
    PcmS24 = 2,
    PcmS32 = 3,
    Float32 = 4,
    Compressed = 5,
    Pcm8 = 6,
    Float64 = 7,
}

/// What a file turned out to be: `ClockworkAudioInfo` without its size field.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Info {
    pub format: u32,
    pub encoding: u32,
    pub channels: u32,
    pub sample_rate: u32,
    pub source_bits: u32,
    /// From a probe, what the header says; from a decode, what came out.
    pub frames: u64,
}

/// Why a file was not decoded, each the `ClockworkStatus` a caller gets.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Refusal {
    /// Bytes that are no format this build reads: `CLOCKWORK_E_VERSION`.
    NotAudio,
    /// A known container that does not parse: `CLOCKWORK_E_ARG`.
    Malformed,
    /// More float than the limit allows: `CLOCKWORK_E_TOO_BIG`.
    TooBig,
    /// The output could not grow: `CLOCKWORK_E_NOMEM`.
    NoMemory,
}

impl Refusal {
    /// The numeric `ClockworkStatus`.
    pub fn status(self) -> i32 {
        match self {
            Refusal::NotAudio => 2,
            Refusal::Malformed => 1,
            Refusal::TooBig => 7,
            Refusal::NoMemory => 9,
        }
    }
}

/// Where decoded frames go: a growing buffer of the caller's choosing.
pub trait Output {
    /// Append interleaved samples; false when there is no room to grow.
    fn append(&mut self, samples: &[f32]) -> bool;
}

impl Output for Vec<f32> {
    fn append(&mut self, samples: &[f32]) -> bool {
        self.extend_from_slice(samples);
        true
    }
}

/// What the bytes are, from their first bytes alone.
pub fn sniff(bytes: &[u8]) -> Format {
    container::sniff(bytes)
}

/// The headers alone: what the file is and how long it says it is, with an
/// uncompressed file's length bounded by the bytes actually present.
pub fn probe(bytes: &[u8]) -> Result<Info, Refusal> {
    let opened = open(bytes)?;
    Ok(opened.info)
}

/// The whole file, decoded into `out`, with no more than `max_bytes` of float
/// handed over: a header that claims more is refused before a frame is
/// decoded, and a file that yields more is refused the moment it does. The
/// info's frame count is what came out.
pub fn decode(bytes: &[u8], max_bytes: u64, out: &mut dyn Output) -> Result<Info, Refusal> {
    let mut opened = open(bytes)?;
    let bytes_per_frame = u64::from(opened.info.channels) * 4;
    if opened.info.frames.saturating_mul(bytes_per_frame) > max_bytes {
        return Err(Refusal::TooBig);
    }

    let mut decoder = symphonia::default::get_codecs()
        .make_audio_decoder(&opened.params, &AudioDecoderOptions::default()) // gapless on: delay and padding trimmed
        .map_err(|_| Refusal::Malformed)?;

    let mut block: Vec<f32> = Vec::new();
    let mut frames: u64 = 0;
    let mut handed: u64 = 0;
    loop {
        let packet = match opened.reader.next_packet() {
            Ok(Some(p)) => p,
            Ok(None) => break,
            // A file cut short ends here, with what was decoded.
            Err(Error::IoError(_)) => break,
            Err(_) => {
                if frames > 0 {
                    break;
                }
                return Err(Refusal::Malformed);
            }
        };
        if packet.track_id != opened.track_id {
            continue;
        }
        let decoded = match decoder.decode(&packet) {
            Ok(buf) => buf,
            // One bad frame in a stream is skipped, as every player skips it.
            Err(Error::DecodeError(_)) => continue,
            Err(Error::IoError(_)) => break,
            Err(_) => {
                if frames > 0 {
                    break;
                }
                return Err(Refusal::Malformed);
            }
        };
        let n = decoded.frames() as u64;
        if n == 0 {
            continue;
        }
        // A frame decoded at a layout other than the stream's (an MP3 frame
        // header can say mono at 24 kHz under a stereo 44.1 kHz stream) would
        // put fewer samples in the block than frames times channels promises.
        // Stop at it with what played at the stream's layout; a file that
        // opens like that is refused.
        let spec = decoded.spec();
        if spec.channels().count() as u32 != opened.info.channels
            || spec.rate() != opened.info.sample_rate
        {
            if frames > 0 {
                break;
            }
            return Err(Refusal::Malformed);
        }
        handed += n * bytes_per_frame;
        if handed > max_bytes {
            return Err(Refusal::TooBig);
        }
        decoded.copy_to_vec_interleaved::<f32>(&mut block);
        if !out.append(&block) {
            return Err(Refusal::NoMemory);
        }
        frames += n;
    }
    opened.info.frames = frames;
    Ok(opened.info)
}

struct Opened<'a> {
    reader: Box<dyn FormatReader + 'a>,
    track_id: u32,
    params: AudioCodecParameters,
    info: Info,
}

fn open(bytes: &[u8]) -> Result<Opened<'_>, Refusal> {
    let (bytes, format) = container::body(bytes);
    let source: Box<dyn MediaSource + '_> = match format {
        Format::Unknown => return Err(Refusal::NotAudio),
        Format::Wav | Format::Aiff | Format::Rf64 | Format::W64 => {
            Box::new(container::normalise(bytes, format).ok_or(Refusal::Malformed)?)
        }
        Format::Flac | Format::Ogg | Format::Mp3 => Box::new(Cursor::new(bytes)),
    };
    let mss = MediaSourceStream::new(source, MediaSourceStreamOptions::default());
    // Only the reader for the format the bytes were sniffed as. Symphonia's
    // stock probe scans a stream for the marker of any format it knows, so
    // a WAV header buried in what the bytes said was an MP3 would reach the
    // WAV reader past the normaliser.
    let mut probe = Probe::new();
    match format {
        Format::Unknown => return Err(Refusal::NotAudio),
        Format::Wav | Format::Rf64 | Format::W64 => probe.register_format::<WavReader<'_>>(),
        Format::Aiff => probe.register_format::<AiffReader<'_>>(),
        Format::Flac => probe.register_format::<FlacReader<'_>>(),
        Format::Ogg => probe.register_format::<OggReader<'_>>(),
        Format::Mp3 => probe.register_format::<MpaReader<'_>>(),
    }
    let reader = probe
        .probe(
            &Hint::new(),
            mss,
            FormatOptions::default(),
            MetadataOptions::default(),
        )
        .map_err(|_| Refusal::Malformed)?;

    let track = reader
        .default_track(TrackType::Audio)
        .ok_or(Refusal::Malformed)?;
    let params = match &track.codec_params {
        Some(CodecParameters::Audio(p)) => p.clone(),
        _ => return Err(Refusal::Malformed),
    };
    let channels = params.channels.as_ref().map(|c| c.count()).unwrap_or(0) as u32;
    let sample_rate = params.sample_rate.unwrap_or(0);
    if channels == 0 || sample_rate == 0 {
        return Err(Refusal::Malformed);
    }
    let (encoding, source_bits) = describe(&params);
    let info = Info {
        format: format as u32,
        encoding: encoding as u32,
        channels,
        sample_rate,
        source_bits,
        frames: track.num_frames.unwrap_or(0),
    };
    Ok(Opened {
        track_id: track.id,
        reader,
        params,
        info,
    })
}

/// The encoding and the bits per sample a codec id stands for.
fn describe(p: &AudioCodecParameters) -> (Encoding, u32) {
    let id: AudioCodecId = p.codec;
    let bits = p.bits_per_sample.unwrap_or(0);
    match id {
        CODEC_ID_PCM_U8 | CODEC_ID_PCM_S8 => (Encoding::Pcm8, 8),
        CODEC_ID_PCM_S16LE | CODEC_ID_PCM_S16BE => (Encoding::PcmS16, 16),
        CODEC_ID_PCM_S24LE | CODEC_ID_PCM_S24BE => (Encoding::PcmS24, 24),
        CODEC_ID_PCM_S32LE | CODEC_ID_PCM_S32BE => (Encoding::PcmS32, 32),
        CODEC_ID_PCM_F32LE | CODEC_ID_PCM_F32BE => (Encoding::Float32, 32),
        CODEC_ID_PCM_F64LE | CODEC_ID_PCM_F64BE => (Encoding::Float64, 64),
        CODEC_ID_PCM_ALAW | CODEC_ID_PCM_MULAW => (Encoding::Compressed, 8),
        CODEC_ID_ADPCM_IMA_WAV | CODEC_ID_ADPCM_MS => (Encoding::Compressed, 4),
        CODEC_ID_FLAC => match bits {
            8 => (Encoding::Pcm8, 8),
            16 => (Encoding::PcmS16, 16),
            24 => (Encoding::PcmS24, 24),
            0 => (Encoding::Unknown, 0),
            _ => (Encoding::PcmS32, bits),
        },
        CODEC_ID_MP3 | CODEC_ID_VORBIS => (Encoding::Compressed, 0),
        _ => match p.sample_format {
            Some(SampleFormat::U8) | Some(SampleFormat::S8) => (Encoding::Pcm8, 8),
            Some(SampleFormat::S16) => (Encoding::PcmS16, 16),
            Some(SampleFormat::S24) => (Encoding::PcmS24, 24),
            Some(SampleFormat::S32) => (Encoding::PcmS32, 32),
            Some(SampleFormat::F32) => (Encoding::Float32, 32),
            Some(SampleFormat::F64) => (Encoding::Float64, 64),
            _ => (Encoding::Unknown, bits),
        },
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::path::PathBuf;

    fn fixtures() -> PathBuf {
        PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../../test/fixtures/audio")
    }

    fn fixture(name: &str) -> Vec<u8> {
        std::fs::read(fixtures().join(name)).unwrap_or_else(|e| panic!("{name}: {e}"))
    }

    fn all_fixtures() -> Vec<(String, Vec<u8>)> {
        let mut v: Vec<(String, Vec<u8>)> = std::fs::read_dir(fixtures())
            .unwrap()
            .map(|e| e.unwrap().path())
            .filter(|p| {
                !matches!(
                    p.extension().and_then(|e| e.to_str()),
                    Some("f32") | Some("py")
                )
            })
            .map(|p| {
                (
                    p.file_name().unwrap().to_string_lossy().into_owned(),
                    std::fs::read(&p).unwrap(),
                )
            })
            .collect();
        v.sort();
        assert!(v.len() >= 30);
        v
    }

    #[test]
    fn a_format_buried_behind_another_is_not_reached() {
        // The bytes say MP3, so the MP3 reader is the only one that reads
        // them. A WAV behind the sync is never found by scanning: scanning
        // would hand a fmt chunk to the decoder past the WAV normaliser.
        let mut d = vec![0xFF, 0xFB, 0x90, 0x00];
        d.extend_from_slice(&[0u8; 240]);
        d.extend_from_slice(&fixture("wav-s16.wav"));
        assert_eq!(sniff(&d), Format::Mp3);
        assert_eq!(probe(&d), Err(Refusal::Malformed));
        let mut out = Vec::new();
        assert_eq!(decode(&d, u64::MAX, &mut out), Err(Refusal::Malformed));
        assert!(out.is_empty());
    }

    /// A RIFF/WAVE of these chunks, each padded to an even length.
    fn riff_wave(chunks: &[(&[u8; 4], Vec<u8>)]) -> Vec<u8> {
        let mut body = b"WAVE".to_vec();
        for (id, payload) in chunks {
            body.extend_from_slice(*id);
            body.extend_from_slice(&(payload.len() as u32).to_le_bytes());
            body.extend_from_slice(payload);
            if payload.len() % 2 == 1 {
                body.push(0);
            }
        }
        let mut d = b"RIFF".to_vec();
        d.extend_from_slice(&(body.len() as u32).to_le_bytes());
        d.extend_from_slice(&body);
        d
    }

    /// A PCM fmt payload: format tag, channels, 44.1 kHz, 16 bits. The byte
    /// rate and block align wrap, as a hostile header's would.
    fn pcm_fmt(tag: u16, channels: u16) -> Vec<u8> {
        let mut f = Vec::new();
        f.extend_from_slice(&tag.to_le_bytes());
        f.extend_from_slice(&channels.to_le_bytes());
        f.extend_from_slice(&44100u32.to_le_bytes());
        f.extend_from_slice(&(88200u32.wrapping_mul(u32::from(channels))).to_le_bytes());
        f.extend_from_slice(&(2u16.wrapping_mul(channels)).to_le_bytes());
        f.extend_from_slice(&16u16.to_le_bytes());
        f
    }

    /// A WAVE_FORMAT_EXTENSIBLE fmt payload of 16-bit PCM: 40 bytes, with a
    /// speaker position for each channel in `mask`.
    fn extensible_fmt(channels: u16, mask: u32) -> Vec<u8> {
        let mut f = pcm_fmt(0xFFFE, channels);
        f.extend_from_slice(&22u16.to_le_bytes()); // extension size
        f.extend_from_slice(&16u16.to_le_bytes()); // valid bits
        f.extend_from_slice(&mask.to_le_bytes());
        f.extend_from_slice(&[
            0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38,
            0x9B, 0x71,
        ]); // KSDATAFORMAT_SUBTYPE_PCM
        f
    }

    /// 100 stereo frames of 16-bit samples counting up in steps of 100.
    fn stereo_samples() -> Vec<u8> {
        (0..200i16).flat_map(|i| (i * 100).to_le_bytes()).collect()
    }

    fn decodes_as_the_stereo_samples(d: &[u8]) {
        let mut out = Vec::new();
        let info = decode(d, u64::MAX, &mut out).expect("decodes");
        assert_eq!((info.channels, info.frames), (2, 100));
        assert_eq!(out[1], 100.0 / 32768.0);
        assert_eq!(out[199], 19_900.0 / 32768.0);
    }

    #[test]
    fn a_list_of_odd_length_before_the_data_is_stepped_over() {
        // A cue label list ("adtl") whose length is odd, so a pad byte
        // follows it. Symphonia's list skip read that byte and its chunk walk
        // read it again, one byte past the data chunk's header.
        let mut adtl = b"adtl".to_vec();
        adtl.extend_from_slice(b"label");
        let d = riff_wave(&[
            (b"fmt ", pcm_fmt(1, 2)),
            (b"LIST", adtl),
            (b"data", stereo_samples()),
        ]);
        decodes_as_the_stereo_samples(&d);
    }

    #[test]
    fn a_format_chunk_longer_than_its_reader_reads_is_skipped_to_its_end() {
        // A WAVE_FORMAT_EXTENSIBLE fmt of 64 bytes, of which symphonia reads
        // 40. The other 24 hold a fmt chunk declaring 65,520 channels: read
        // as the next chunk, it overflows symphonia's block align sum.
        let mut ext = extensible_fmt(2, 3); // front left, front right
        ext.extend_from_slice(b"fmt ");
        ext.extend_from_slice(&16u32.to_le_bytes());
        ext.extend_from_slice(&pcm_fmt(1, 65_520));
        assert_eq!(ext.len(), 64);
        let d = riff_wave(&[(b"fmt ", ext), (b"data", stereo_samples())]);
        decodes_as_the_stereo_samples(&d);
    }

    /// An extensible WAV of 10 frames, every sample its channel's number.
    fn numbered_channels(channels: u16, mask: u32) -> Vec<u8> {
        let frame: Vec<u8> = (0..channels).flat_map(u16::to_le_bytes).collect();
        riff_wave(&[
            (b"fmt ", extensible_fmt(channels, mask)),
            (b"data", frame.repeat(10)),
        ])
    }

    #[test]
    fn a_wav_with_no_speaker_mask_is_read_up_to_the_18_positions_there_are() {
        for channels in 1..=18u16 {
            let mut out = Vec::new();
            let info = decode(&numbered_channels(channels, 0), u64::MAX, &mut out)
                .unwrap_or_else(|r| panic!("{channels} channels: {r:?}"));
            assert_eq!((info.channels, info.frames), (u32::from(channels), 10));
            let last_frame = &out[out.len() - usize::from(channels)..];
            for (c, &s) in last_frame.iter().enumerate() {
                assert_eq!(s, c as f32 / 32768.0, "channel {c} of {channels}");
            }
        }
    }

    #[test]
    fn a_wav_with_more_channels_than_speaker_positions_is_refused() {
        // Symphonia gives each channel the mask leaves out a bit of its own.
        // From 32 missing bits on, its 32-bit shift overflowed: a panic in a
        // debug build, and in a release build a shift by the count modulo
        // 32, so a file of 40 channels was read as 8 and five times as long.
        for mask in [0, 0x3, 0xFF, 0x8000_0000] {
            for channels in 19..=70u16 {
                let d = numbered_channels(channels, mask);
                let what = format!("{channels} channels, mask {mask:#x}");
                assert_eq!(probe(&d), Err(Refusal::Malformed), "{what}");
                let mut out = Vec::new();
                assert_eq!(
                    decode(&d, u64::MAX, &mut out),
                    Err(Refusal::Malformed),
                    "{what}"
                );
                assert!(out.is_empty(), "{what}");
            }
        }
    }

    #[test]
    fn a_speaker_mask_with_its_top_bit_set_is_refused() {
        // No speaker position has that bit, and there is no bit above it for
        // the channel the mask leaves out: the shift for one overflowed.
        assert_eq!(
            probe(&numbered_channels(2, 0x8000_0000)),
            Err(Refusal::Malformed)
        );
    }

    #[test]
    fn an_id3_tag_in_front_of_a_flac_is_a_flac() {
        // Some taggers put an ID3v2 tag in front of a FLAC. The tag is
        // stepped over and the file is read, and reported, as the FLAC it is.
        let tagged = fixture("mp3-id3v2.mp3");
        assert_eq!(&tagged[..3], b"ID3");
        let size = tagged[6..10]
            .iter()
            .fold(0usize, |n, &b| (n << 7) | usize::from(b & 0x7F));
        let tag = &tagged[..10 + size];
        let flac = fixture("flac-s16.flac");
        let mut d = tag.to_vec();
        d.extend_from_slice(&flac);
        assert_eq!(sniff(&d), Format::Flac);
        let mut plain = Vec::new();
        let want = decode(&flac, u64::MAX, &mut plain).unwrap();
        let mut out = Vec::new();
        let got = decode(&d, u64::MAX, &mut out).unwrap();
        assert_eq!(got, want);
        assert_eq!(out, plain);
    }

    #[test]
    fn every_fixture_probes_and_decodes_to_the_length_it_says() {
        for (name, bytes) in all_fixtures() {
            let probed = probe(&bytes).unwrap_or_else(|r| panic!("{name}: probe {r:?}"));
            let mut out = Vec::new();
            let decoded = decode(&bytes, u64::MAX, &mut out)
                .unwrap_or_else(|r| panic!("{name}: decode {r:?}"));
            assert_eq!(
                out.len() as u64,
                decoded.frames * u64::from(decoded.channels),
                "{name}"
            );
            // An MP3 with no Xing or LAME header says nothing about its
            // length; the probe says zero and a decode finds out.
            if probed.frames != 0 || !name.starts_with("mp3") {
                assert_eq!(
                    probed.frames, decoded.frames,
                    "{name}: a probe's length is the decode's"
                );
            }
            assert_eq!(probed.format, decoded.format, "{name}");
            assert!(decoded.frames > 0, "{name}");
        }
    }

    #[test]
    fn every_fixture_cut_at_every_97th_byte_is_refused_or_decoded_short() {
        for (name, bytes) in all_fixtures() {
            let whole = decode(&bytes, u64::MAX, &mut Vec::new()).unwrap();
            let mut cut = 1;
            while cut < bytes.len() {
                let mut out = Vec::new();
                match decode(&bytes[..cut], u64::MAX, &mut out) {
                    Ok(info) => {
                        assert_eq!(info.channels, whole.channels, "{name} at {cut}");
                        assert!(info.frames <= whole.frames, "{name} at {cut}");
                        assert_eq!(
                            out.len() as u64,
                            info.frames * u64::from(info.channels),
                            "{name} at {cut}"
                        );
                    }
                    Err(Refusal::Malformed) | Err(Refusal::NotAudio) => {}
                    Err(r) => panic!("{name} at {cut}: {r:?}"),
                }
                cut += 97;
            }
        }
    }

    #[test]
    fn the_limit_holds_a_claim_and_a_yield() {
        let wav = fixture("wav-s16.wav");
        assert_eq!(decode(&wav, 10_000, &mut Vec::new()), Err(Refusal::TooBig));
        assert!(decode(&wav, 4410 * 8, &mut Vec::new()).is_ok());
        let mp3 = fixture("mp3-cbr.mp3");
        assert_eq!(decode(&mp3, 10_000, &mut Vec::new()), Err(Refusal::TooBig));
        // Yield past the claim: the LAME tag's count is trusted up front, then
        // every frame is counted. The no-Xing file claims nothing and is held
        // to the limit as it decodes.
        let noxing = fixture("mp3-noxing.mp3");
        assert_eq!(probe(&noxing).unwrap().frames, 0);
        assert_eq!(
            decode(&noxing, 10_000, &mut Vec::new()),
            Err(Refusal::TooBig)
        );
    }

    #[test]
    fn an_output_that_cannot_grow_is_no_memory() {
        struct Full;
        impl Output for Full {
            fn append(&mut self, _: &[f32]) -> bool {
                false
            }
        }
        assert_eq!(
            decode(&fixture("flac-s16.flac"), u64::MAX, &mut Full),
            Err(Refusal::NoMemory)
        );
    }

    #[test]
    fn what_is_not_audio_is_said_so() {
        assert_eq!(probe(b""), Err(Refusal::NotAudio));
        assert_eq!(probe(b"not audio, a sentence"), Err(Refusal::NotAudio));
        assert_eq!(probe(&[0u8; 64]), Err(Refusal::NotAudio));
        assert_eq!(probe(b"RIFF"), Err(Refusal::NotAudio));
        assert_eq!(probe(b"RIFF\0\0\0\0WAVE"), Err(Refusal::Malformed));
    }

    /// The fuzz seeds and regression inputs (corpus/), through the fuzz
    /// body as a test: deterministic, on every push.
    #[test]
    fn the_fuzz_corpus_replays() {
        let n = clockwork_corpus::replay(env!("CARGO_MANIFEST_DIR"), exercise);
        assert!(n > 0, "no corpus under rust/clockwork-audio-decode/corpus");
    }
}
