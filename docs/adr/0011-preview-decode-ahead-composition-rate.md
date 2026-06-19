---
status: accepted
---

# Preview plays a per-track decode-ahead frame cache sampled at a fixed composition rate

## Context

Audio preview already runs the right shape (ADR-0007): `audio_loop` + `Mixer`
decode/resample/sum ahead of the device into the `AudioSink` ring (the
pre-decode buffer), and Oboe drains it at a fixed hardware sample rate as the
master clock. Audio has no frame-rate problem — everything resamples to one rate
and sums sample-accurate.

Video was the asymmetric one. The timeline worker pulled the `Compositor`
**synchronously** per output frame, paced to the audio master clock, and took
its cadence from the **top track's PTS**. Lower tracks were re-snapped with
`get_frame_at` (demux seek + decoder flush, ~100ms+) every frame — playback
crawled. ADR-0026's `synced` patch mitigated that, but cadence was still coupled
to a track and any track's inline decode hitch stalled the whole composite.

## Decision

Make video symmetric to audio: a producer/consumer pipeline around the same
master clock.

- **Fixed composition rate.** `Editor::set_project_fps()` (default 30) sets the
  output cadence. Preview emits exactly one composite per composition tick;
  output rate is independent of any track's source fps.

- **Master clock unchanged.** The audio device stays master. The composition
  tick maps off it: `tick += frame_dur`, snapping to the tick grid at `now` when
  it falls behind. With no audio track (or audio EOS), `pace_until` falls back
  to a monotonic wall clock at the same fixed fps.

- **Per-track decode-ahead (`VideoTrackPump`).** Each video track gets a background
  decode thread that sequentially decodes (`VideoTrack::advance_next`, unchanged) into
  a bounded, timeline-stamped ready-ring (~16 ahead, ≤24 total, under the
  GlFrameCache 32-texture budget so a ring entry's texture is never the one being
  recycled). The video analogue of `audio_loop` + ring.
  > **Amended by ADR-0018:** the "~16 ahead" frame count is replaced by a
  > timeline-time depth (`kAheadNs`, 500ms); "≤24 total" (`kRingMaxFrames`)
  > stays as a pure memory ceiling. Eviction also runs from `set_playhead()`,
  > not only `push_frame()`. This makes decode-ahead Speed-correct (ADR-0017).

- **Timestamp sampling (hold-last).** At tick T the Compositor samples each
  pump's ring for the latest frame with `pts ≤ T` (zero-order hold): source fps
  < composition fps repeats, > skips. Underrun (decode behind) holds the track's
  last frame and the tick proceeds — video follows the audio master and never
  stalls A/V sync. A gap contributes black.

- **Preview == Export (frame-identical).** The preview playhead is snapped to
  the absolute composition grid (`k·frame_dur`) on seek/step/play, and each tick
  advances by exactly `frame_dur`. A future lockstep export (ADR-0009) walks the
  same grid and resolves each track with the same "frame covering T" rule
  (`get_frame_at` == the pump's `pts ≤ T` hold-last). So a previewed still — and
  every played frame — is exactly the frame export would produce at that grid
  position. This is the whole reason the cadence is a fixed project rate rather
  than any track's source rate.

- **Seek/scrub.** `Compositor::seek(T)` flushes every pump's ring, repositions
  its decode via `VideoTrack::get_frame_at(T)`, and `wait_pumps_ready` blocks until
  the preview frame lands — then the worker samples + presents it. Mirrors
  audio's `flush_external` + re-anchor. Frame-step moves by one composition
  frame (the project-fps grid), consistent with the fixed-rate model.

- **New layer beside the synchronous one.** `VideoTrackPump` sits above `VideoTrack`; the
  Compositor gains `sample_composite` + a `play/pause/seek` control surface for
  preview. The Compositor's synchronous pull (`get_frame_at`/`advance_next`/
  `step_*`, including the ADR-0026 `synced` sequential advance) is **kept** as
  the building block for deterministic lockstep export (ADR-0009) — it is just
  no longer on the preview hot path. Each `VideoTrack` is owned by exactly one
  consumer at a time: pumps for preview, the synchronous methods for export.

## Considered options

- **Keep synchronous pull + `synced` patch (0026) for preview.** Rejected:
  cadence coupled to a track and any track's inline decode hitch stalls the whole
  composite. Retained only for the (future) export path.
- **Shared decoder threadpool across tracks.** Fewer threads with many tracks
  but needs fair scheduling/preemption. Deferred; one thread per track for now.
- **vsync-driven sampling (Chromium-style).** Closer to the display but must
  handle 2:3-style pulldown between refresh rate and project fps. Deferred.
- **Nearest-frame / frame interpolation sampling.** Deferred; hold-last
  (`pts ≤ T`) is the NLE standard, simple and predictable.
- **Always-on silent Oboe stream as the clock for video-only timelines.**
  Rejected: occupies the audio device for no reason; monotonic fallback suffices.

## Consequences

- New threads + memory: one decode thread per video track plus a bounded ready
  ring; decoded-texture memory is bounded by the existing GlFrameCache budget,
  linear in track count.
- `VideoTrack` lifetime: after `start_pumps()` the pumps own the VideoTracks; the
  Compositor's synchronous methods must not be called until/unless a separate
  (export) Compositor instance is used.
- `set_project_fps()` is new public API (JNI / Kotlin follow); default 30.
