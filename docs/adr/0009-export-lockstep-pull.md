---
status: accepted
---

# Export is a lockstep pull of the same tree into MediaCodec encoders + ffmpeg mux

## Context

Export must produce the *same* composited video and mixed audio as preview, but
deterministically and off any real-time clock (ADR-0003: "the same Compositor
serves real-time preview and lockstep export"). The video Compositor (ADR-0008)
and audio Mixer (ADR-0007) are both pull-by-consumer; export is just a different
consumer. The codebase already has a hardware `AndroidVideoEncoder` (MediaCodec,
zero-copy Surface input) and links ffmpeg (`avformat`, `swresample`).

## Decision

Export is a deterministic **lockstep loop** that pulls the existing tree:

- **Driving (output-grid + streaming, NOT per-frame seek).** The output grid is
  `T_out = N × (1/framerate)`. `Compositor.get_frame_at(start)` seeks **once**;
  thereafter the loop streams forward with `advance_next` and resamples onto the
  grid (hold the latest source-composited frame whose timeline PTS ≤ `T_out`;
  duplicate when the source is slower, drop when faster). This honours
  `ExportConfig.framerate` exactly for any source frame rate. Calling
  `get_frame_at(T)` per output frame is wrong: each call is a keyframe seek, so a
  3-minute clip would seek thousands of times. No real-time clock; back-pressure
  is automatic — the encoder input Surface's BufferQueue blocks `eglSwapBuffers`
  when full, so the loop runs exactly as fast as the encoder drains.
- **Modal, dedicated export Compositor.** `Compositor::get_frame_at` /
  `advance_next` must NOT be used after `start_pumps()` (preview pumps own the
  VideoTracks). Export is therefore **modal**: tear down the preview timeline
  first, build a dedicated Compositor opened **without** `start_pumps()`, and
  drive it synchronously. Preview and export never run concurrently.
- **Video encode.** Reuse `AndroidVideoEncoder` in **Surface-input** mode. A
  dedicated export EGLSurface is created over the encoder's `input_surface()`,
  sharing the Compositor's GL context; each grid frame blits the composite
  texture full-screen (this is where `ExportConfig.width/height` scaling and any
  letterbox happen — the Compositor FBO stays at source resolution) and sets the
  frame PTS via `eglPresentationTimeANDROID`. EOS is `drain()` →
  `signalEndOfInputStream`.
- **Audio encode.** A new `AndroidAudioEncoder` (MediaCodec AAC, Buffer input,
  mirroring `AndroidVideoEncoder` under the same ALooper-callback discipline)
  encodes interleaved S16 PCM at the Mixer canonical rate/channels. The export
  loop pulls f32 canonical blocks from the Mixer and performs the f32→S16
  clamp/convert before pushing buffers to the encoder, keeping the encoder
  MediaCodec-facing rather than making it understand the Mixer domain.
- **Mux.** A portable ffmpeg `avformat` muxer writes mp4, interleaving the H.264
  NALUs and AAC packets by PTS. For the A/V slice it is a multi-sink-pad element
  (`video_sink_pad()` + `audio_sink_pad()`), with each encoder's `src_pad`
  linked through the existing pad model. Encoders may produce packets on their
  own output tasks, but the muxer itself has a single writer thread: sink-pad
  callbacks enqueue per-stream packets / EOS, and the writer serialises all
  `av_interleaved_write_frame` / trailer calls in PTS/DTS order. The
  writer uses a bounded lead window (about one second initially): if one stream
  runs too far ahead of the other stream's earliest queued/unwritten PTS, that
  producer is back-pressured instead of letting the mux queue grow without
  bound. The csd→extradata seam (below) lives inside this element.

**Sequencing.** Built in two increments:

1. *Video-only tracer bullet (done).* Lockstep → Surface encode → mux → playable
   silent mp4 retired the biggest unknowns up front (render-target switch,
   pump↔synchronous switch, the mux seam).
2. *Minimal A/V export loop (done).* The export worker now drives video on the
   frame grid and a dedicated audio worker thread on the Mixer's native
   block grid; both encoders feed the same multi-sink-pad muxer, which
   interleaves by packet PTS. Audio is NOT forced into video-frame chunks.

Concretely:
- `ExportSession` owns a `Compositor` AND a `Mixer`, both opened modally.
- The main worker thread runs the video grid loop and signals EOS to the
  video encoder when the timeline ends.
- A second `audio_thread` pulls Mixer canonical f32 blocks, converts them
  to interleaved S16LE in the export worker (NOT inside the encoder), feeds
  them to `AndroidAudioEncoder::feed_pcm`, and signals EOS at the tail.
- The muxer's writer thread joins everything via the bounded-lead-window
  policy described above; trailer is only written once both EOS events
  have arrived AND both per-stream queues are empty.

Both encoders are MediaCodec (one threading/codec model with the rest of the
Android backend); the muxer is ffmpeg for portability, symmetric with
`FfmpegDemux`.

## Considered options

- **ffmpeg built-in AAC encoder instead of MediaCodec.** Rejected: keeping all
  hardware-codec work on MediaCodec gives one threading discipline and reuses the
  `BaseEncoder` / `AndroidVideoEncoder` skeleton.
- **`AMediaMuxer` instead of ffmpeg avformat.** Considered (fewer moving parts:
  MediaCodec output formats feed it directly, no extradata translation, no
  Annex-B→AVCC conversion), and re-examined for the tracer bullet specifically
  because it would retire the mux step fastest. Still rejected: we keep the
  portable `avformat` path so the muxer isn't Android-bound and can be reused
  off-device later; the encoders' `codec_data` caps are already muxer-agnostic.
  The cost is the csd→extradata seam, accepted up front.
- **A self-clocked pushing export pipeline.** Rejected by ADR-0003: a
  free-running pusher serves neither deterministic stepping nor frame-accuracy.

## Consequences

- A new `AndroidAudioEncoder` is added; the video encoder is reused as-is.
- The ffmpeg muxer grows multiple sink pads and must not write the trailer until
  every enabled stream has delivered EOS. Video-only export remains possible by
  enabling only the video stream; A/V export waits for both video and audio EOS.
- The muxer is multi-producer / single-writer. Direct concurrent writes into
  `AVFormatContext` are forbidden; encoded packet producers enqueue, one mux
  writer owns ordering, interleave, and finalisation. Its queues are bounded by
  stream lead, not unbounded memory.
- Export reuses the Compositor + Mixer wholesale — no second composite/mix
  implementation, so export matches preview by construction.
- The csd→extradata adapter is the one Android↔ffmpeg seam in the export path.
  Concretely it does two things: (1) once, parse the Annex-B SPS/PPS from the
  encoder's `CODEC_CONFIG` (`BufferFlag::HeaderConfig`) packet into an `avcC`
  box written to `AVStream->codecpar->extradata`, deferring `avformat_write_header`
  until that packet arrives; (2) per packet, rewrite Annex-B start codes into
  4-byte AVCC length prefixes before `av_interleaved_write_frame`. For the tracer
  bullet we assume no B-frames (MediaCodec default), so PTS == DTS, monotonic.
- Export is modal — it tears down and later rebuilds the preview timeline, adding
  a re-prepare cost around an export, which is acceptable for a modal operation.
- True frame-rate / resolution conversion is honoured from the start (driven by
  `ExportConfig`), not approximated by a 1:1 source→output assumption.
