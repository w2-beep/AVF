# Android audio: decode with libavcodec (software) instead of MediaCodec

> **Status: in progress.** Design accepted as **ADR-0047** (configurable audio
> decode backend, default software). Scope extended beyond the original
> "replace MediaCodec": the backend is now **selectable** (`AudioDecodeMode`
> {Auto, Software, Hardware}), so `AndroidAudioDecoder` stays as the hardware
> fallback while `FfmpegAudioDecoder` (libavcodec) becomes the default. The
> encoder-delay (negative-pts priming) half of the bug is already fixed by
> `AudioTrackSource::skip_to` (sample-accurate seek); this issue tracks the
> software decoder that also removes the MediaCodec startup warmup-silence.
>
> **Caveat found during design:** the prebuilt FFmpeg ships Android-only today
> (`ffmpeg::all` gate in `src/platforms/ffmpeg/CMakeLists.txt`), so the
> "host-testable" benefit below only materialises once a host FFmpeg target
> exists; until then the decode-level test is gated behind `ffmpeg::all`.

## Background — the bug that surfaced this

Multi-clip playback had an audible ~10–20 ms break ("断一下") at a clip seam
when the next clip's source starts at/near source-time 0. Instrumented
diagnosis (`[bdry]` logs in `audio_track.cc`, since removed) showed the first
emitted block of such a clip was pure digital silence (`peak=0.0000`), while
`host ffmpeg` decoding the *same* file shows real (quiet) content from pts 0
(first 100 ms peak ≈ 0.027). So the silence is introduced by our **device
decode path (Android MediaCodec AAC)**, not by the file.

Two distinct leading-silence sources:

1. **AAC encoder delay / priming** — the standard ~2048-sample (≈46 ms @ 44.1k)
   pre-roll the demux labels with *negative* pts. **Already fixed:**
   `AudioTrackSource::get_block_at` now calls `skip_to(target_ns)`, which drops
   every decoded frame with pts < target so the first emitted sample lands
   exactly on the requested source time (also makes every re-anchor seek
   sample-accurate). `src_pts` went from `-46ms` → `0ms` after this.

2. **MediaCodec's own startup warmup** — after create/flush the hardware AAC
   decoder still emits ~1 frame of zeros *past* pts 0. `skip_to` can't trim this
   (it's at pts ≥ target). **Confirmed it only bites when the clip starts at
   source ≈ 0:** a clip trimmed to start mid-source (tested at 57.8 s) has a
   non-zero first block (`peak=0.1184`) — the demux seeks to a keyframe *before*
   the target, so the codec warms up on those packets and is hot by the target.
   At source 0 there is no pre-roll material before 0, so the warmup zeros land
   on the content we want to emit.

libavcodec (software) applies the AAC `initial_padding` / `skip_samples` gapless
trim itself and has no hardware start/flush warmup, so switching the audio
decoder to software removes source (2) at the root — and lets `skip_to`'s hack
optionally retire to just the "sample-accurate seek" role.

## What to build

Replace the audio decode element only — `FfmpegDemux → AndroidAudioDecoder
(MediaCodec) → PcmCollector` becomes `FfmpegDemux → FfmpegAudioDecoder
(libavcodec) → PcmCollector`. **Video stays on MediaCodec** (1080p HEVC needs
hardware). New element implements the existing `BaseDecoder` contract
(`set_format` / `handle_frame` / `drain` + flush on seek) using
`avcodec_send_packet` / `avcodec_receive_frame`, output S16/FLT interleaved,
pts passthrough.

Swap point is local: `AudioTrackSource::open()` constructs `AndroidAudioDecoder`
in exactly one place (`src/platforms/android/audio_track_source.cc`).

## Why (pros)

- Removes the source-0 warmup-silence gap at the root (host ffmpeg proves clean
  content from pts 0).
- Software AAC is deterministic and **host-testable** (MediaCodec only runs on
  device) — audio decode can get unit-test coverage.
- Simpler, safer element: synchronous send/receive, no MediaCodec ALooper
  callback-thread hazards or flush-deadlock dance (see
  `mediacodec-callback-thread.mdc`).
- Frees a scarce hardware codec slot (we open many sources + prefetch); audio on
  a HW slot is wasteful.
- Consistent cross-device behaviour (no vendor MediaCodec variance).

## Cost / risk

- **FFmpeg rebuild: none.** The bundled build already enables the software
  decoders (`thirdparty/ffmpeg/build_android.sh:122`:
  `--enable-decoder=...,aac,aac_latm,mp3,vorbis,opus,flac,...,ac3,eac3`) and
  `ff_aac_decoder` is present in `libavcodec.a`. **Zero binary-size delta.**
- New `FfmpegAudioDecoder` element ≈ 150–250 lines; risk medium-low, localized
  to the audio path.
- **Decode CPU is negligible** (measured): host decodes 234.7 s of stereo 44.1k
  AAC in 0.184 s CPU ≈ 1275× realtime, ~16 µs per ~21 ms block. Phone estimate
  (50–100× realtime) ≈ 0.2–0.4 ms per block, < 2 % of one core. Decode latency
  is *lower* than MediaCodec (no HW start/flush, no async round-trip).
- **Must wire `initial_padding`/CSD through to the decoder** so libavcodec
  auto-applies the gapless trim. Today caps carry CSD-0 (AudioSpecificConfig)
  but not necessarily `initial_padding` — open the codec from the stream's
  `codecpar` (which has it) or convey the skip-samples count explicitly,
  otherwise software won't auto-trim the priming either.

## Before implementing — verify

- [ ] Export path (`ffmpeg_mux_sink` / `Editor::prepare` export branch) does not
      depend on `AndroidAudioDecoder` (expected: export has its own path).
- [ ] Any other consumers of `AndroidAudioDecoder` besides `AudioTrackSource`.

## Related

- ADR-0005 (A/V split per-clip demux), ADR-0007 (audio unified pull mixer),
  ADR-0017 (per-clip speed curve — pre-roll alignment for the stretcher, the
  analogue of decoder pre-roll discussed here).
- `AudioTrackSource::skip_to` (the encoder-delay half, already shipped).
