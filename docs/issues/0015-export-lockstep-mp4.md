# Export: lockstep pull → MediaCodec encoders → ffmpeg avformat mp4

> Source: ADR-0009. End-to-end deliverable.

## What to build

A deterministic, off-real-time-clock export that pulls the existing tree:

- A lockstep loop steps `timeline_T` by `1/framerate`; per step it renders
  `Compositor.get_frame_at(T)` and pulls the matching audio block from `Mixer`.
- Video: reuse `AndroidVideoEncoder` (Surface input) — the Compositor renders the
  composite directly onto the encoder's input Surface (no readback).
- Audio: new `AndroidAudioEncoder` (MediaCodec AAC, Buffer input) encodes the
  canonical-domain mix.
- Mux: an ffmpeg `avformat` muxer writes mp4, interleaving H.264 + AAC by PTS,
  with a csd→extradata adapter for each encoder.

`Editor::start_export(config, progress_cb, done_cb)` drives this and reports
progress / completion.

## Acceptance criteria

- [ ] Exporting a multi-clip / multi-track timeline produces a playable mp4 whose
      video composite and audio mix match the preview.
- [ ] Output is deterministic (re-running yields the same frame count / duration);
      no frames dropped.
- [ ] A/V are in sync in the output file.
- [ ] progress_cb reports monotonic progress; done_cb fires once on success/fail.
- [ ] Effects / opacity / gaps are reflected in the exported file.

## Blocked by

- 0013 (multi-track video compositing)
- 0014 (audio pull Mixer)
