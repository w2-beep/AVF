---
status: proposed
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

- **Driving.** Step `timeline_T` by `1/framerate` per output frame. For each
  step, render `Compositor.get_frame_at(T)` and pull the matching audio block
  from the `Mixer`. No real-time clock; the loop runs as fast as the encoders
  drain.
- **Video encode.** Reuse `AndroidVideoEncoder` in **Surface-input** mode: the
  Compositor renders the composite directly onto the encoder's input Surface (no
  readback), reusing the same GL composite as preview with a different render
  target.
- **Audio encode.** A new `AndroidAudioEncoder` (MediaCodec AAC, Buffer input,
  mirroring `AndroidVideoEncoder` under the same ALooper-callback discipline)
  encodes the canonical-domain PCM the Mixer produces.
- **Mux.** A portable ffmpeg `avformat` muxer writes mp4, interleaving the H.264
  NALUs and AAC packets by PTS. A small adapter translates each encoder's
  MediaCodec `codec_data` (csd) into avformat `extradata`.

Both encoders are MediaCodec (one threading/codec model with the rest of the
Android backend); the muxer is ffmpeg for portability, symmetric with
`FfmpegDemux`.

## Considered options

- **ffmpeg built-in AAC encoder instead of MediaCodec.** Rejected: keeping all
  hardware-codec work on MediaCodec gives one threading discipline and reuses the
  `BaseEncoder` / `AndroidVideoEncoder` skeleton.
- **`AMediaMuxer` instead of ffmpeg avformat.** Considered (fewer moving parts:
  MediaCodec output formats feed it directly, no extradata translation), but
  rejected for the portable `avformat` path so the muxer isn't Android-bound and
  can be reused off-device later; the encoders' `codec_data` caps are already
  muxer-agnostic.
- **A self-clocked pushing export pipeline.** Rejected by ADR-0003: a
  free-running pusher serves neither deterministic stepping nor frame-accuracy.

## Consequences

- A new `AndroidAudioEncoder` and an ffmpeg-`avformat` muxer element are added;
  the video encoder is reused as-is.
- Export reuses the Compositor + Mixer wholesale — no second composite/mix
  implementation, so export matches preview by construction.
- The csd→extradata adapter is the one Android↔ffmpeg seam in the export path.
