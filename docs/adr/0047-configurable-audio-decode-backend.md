---
status: accepted
amends: ADR-0005 (A/V split per-clip demux — the audio branch's decoder element is now backend-selectable), issue 0027 (audio software decode; this ADR is its implementation, extended with a hardware fallback switch)
---

# Audio decode backend is selectable (software libavcodec / hardware MediaCodec), default software

## Context

The audio branch (`FfmpegDemux → decoder → PcmCollector`, ADR-0005/0007) decoded
AAC/MP3/… with `AndroidAudioDecoder` (MediaCodec). Issue 0027 diagnosed two
leading-silence sources on that path:

1. **AAC encoder-delay priming** (~2048 samples at negative pts) — already
   handled by `AudioTrackSource::skip_to` (sample-accurate seek).
2. **MediaCodec startup warmup** — after create/flush the hardware AAC decoder
   emits ~1 frame of zeros *past* pts 0. `skip_to` can't trim it (it is at
   pts ≥ target). It only bites when a clip starts at source-time ≈ 0, and
   shows up as the audible "断一下" at a clip seam.

`libavcodec` (software) applies the AAC `initial_padding` / `skip_samples`
gapless trim itself and has no hardware start/flush warmup, so a software decode
removes source (2) at the root. Software AAC is also cheap (issue 0027: measured
~1275× realtime on host; < 2 % of one core on device), deterministic across
vendors, and frees a scarce hardware codec slot.

The decoder is already isolated behind the `BaseDecoder` contract
(`set_format` / `handle_frame` / `drain`, output `audio/x-raw S16LE
interleaved`). Downstream (`PcmCollector`, the `libswresample` re-chunk in
`AudioTrackSource`, `skip_to`) depends only on that raw-caps contract, not on the
concrete decoder type. So the backend is swappable at one construction point.

## Decision

**Introduce `FfmpegAudioDecoder` (a `BaseDecoder` backed by libavcodec) and make
the audio decode backend selectable per `AudioTrackSource` via an
`AudioDecodeMode { Auto, Software, Hardware }`. `Auto` resolves to Software.
Software is the default.**

- `FfmpegAudioDecoder` lives under `src/platforms/ffmpeg/` (same gate as the
  demux: compiled only when `ffmpeg::all` is available) and is registered as
  `ffmpeg.audiodecoder`. It decodes with `avcodec_send_packet` /
  `avcodec_receive_frame`, converts output to canonical **S16LE interleaved**,
  and emits `audio/x-raw` caps — byte-for-byte the same downstream contract as
  `AndroidAudioDecoder`.
- The mode is threaded `Editor → AudioTrack → AudioTrackSource::set_decode_mode`
  (before `open()`), mirroring `set_source_url`. `open()` picks the concrete
  decoder in one factory `switch`; the link / caps-event / PAUSED handshake is
  unchanged (both decoders expose the same `BaseTransform` pads).
- `AudioTrackSource::Impl::adec` is held as `std::shared_ptr<BaseDecoder>`
  instead of the concrete `AndroidAudioDecoder`.

**Gapless / padding metadata is NOT handled in the decoder.** libavcodec's
automatic gapless trim (`AVCodecParameters::initial_padding` /
`trailing_padding` / `seek_preroll`) is driven by `AV_PKT_DATA_SKIP_SAMPLES`
side data that libavformat attaches during `av_read_frame`. AVF breaks that
chain — the demux converts packets to `Buffer`s (dropping side data) and re-feeds
a *separate* `AVCodecContext` — so none of the three apply automatically. Rather
than re-implement them, `FfmpegAudioDecoder` just propagates each frame's pts
faithfully (best-effort timestamp) and leaves landing to
`AudioTrackSource::skip_to`, which already drops every decoded sample before the
target pts. This is the **single landing authority**, identical to the hardware
`AndroidAudioDecoder` path:

- `initial_padding` (encoder delay): for container-muxed AAC the edit list puts
  the first real sample at pts 0 (priming at negative pts), so `skip_to` drops it.
  A decoder-side sample-count trim was prototyped and **removed**: it would
  double-correct against the edit-list pts. The only uncovered case (raw ADTS
  with no edit list, played from source-0) leaks a few ms of near-silence — the
  same behaviour as the hardware path, acceptable for an editor.
- `trailing_padding`: end-of-stream only; matters just for a clip played to true
  EOS, a few ms of trailing near-silence. Deferred.
- `seek_preroll`: AAC/MP3 = 0; relevant to Opus after a discontinuity. AVF's
  demux seeks to before the target and decodes forward, so the codec pre-rolls
  naturally before `skip_to` lands. Deferred unless exact Opus seek quality is
  needed (then carry `SKIP_SAMPLES` side data across the demux→decoder boundary,
  which fixes all three uniformly).

## Considered options

- **Replace MediaCodec outright (issue 0027's original framing).** Simpler
  surface, but loses the ability to A/B against hardware on-device and to fall
  back if a device/codec misbehaves under software. Keeping a switch costs one
  enum + one factory branch and de-risks rollout. Chosen: keep both, default
  software.
- **Compile-time flag only (`AVF_AUDIO_SW_DECODE`).** No runtime control; can't
  A/B on one build or expose a debug toggle from the demo. Rejected as the
  primary mechanism (a CMake default may still seed the runtime default).
- **Switch MediaCodec from async to sync API instead.** Simplifies threading but
  does NOT remove the warmup-silence or vendor variance (warmup is codec state,
  not an API-mode artifact). Rejected — it doesn't solve the bug issue 0027 is
  about.

## Consequences

- One decoder element added; the swap point is local to `AudioTrackSource::open()`
  plus a setter and a member-type widening. Downstream audio path is untouched.
- **Host-testability is real only where FFmpeg is present. Today the prebuilt
  FFmpeg ships Android-only** (`ffmpeg::all` is gated in
  `src/platforms/ffmpeg/CMakeLists.txt`), so a decode-level unit test does not
  run on the current host build — it must be gated behind `ffmpeg::all` and will
  execute once a host FFmpeg is wired (or on an Android instrumented test).
  This qualifies issue 0027's "host-testable" claim: the win lands only after a
  host FFmpeg target exists.
- Export path is unaffected (it has its own mux/encode path and does not consume
  `AndroidAudioDecoder`); verified before wiring.
- `AndroidAudioDecoder` stays in the tree as the `Hardware` backend (and keeps
  its raw-PCM passthrough). `FfmpegAudioDecoder` handles PCM via libavcodec's
  `pcm_*` decoders, so the software path needs no special passthrough branch.
