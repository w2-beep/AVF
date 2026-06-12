---
status: accepted
---

# A/V are demuxed separately per clip (independent demux contexts)

## Context

A single clip's video and audio are accessed with fundamentally different
patterns. Video is **random-access**: scrubbing, backward steps, and frame-step
jump the read position around (seek to any GOP, decode backward within it).
Audio is **linear**: it streams forward at playback rate and is the master
clock. A single demux read head cannot serve both at once — every backward video
scrub would drag the shared read position back, forcing the audio to either
re-seek (audible breakup) or fight the video for the read position.

## Decision

Each clip opens **two independent demux contexts**: video is owned by the
clip's `VideoTrackSource` (random-access leaf, ADR-0002/0003), and audio runs as a
separate push branch (`demux → adec → asink`) that provides the master clock
(ADR-0004). They seek independently. This is why a single-clip preview shows
two `FfmpegDemux` instances over the same URI.

Only **container parsing + packet reads** are duplicated; decoding is not (video
decodes once in the VideoTrackSource, audio once in the audio branch).

In the current single-track P1, the Editor wires the audio branch directly. In
the full pull-tree model the per-clip audio source feeds the **Mixer** and the
per-clip video `VideoTrackSource` feeds the **Compositor**; the timeline only
orchestrates the cursor and clip activation.

## Considered options

- **Single `ClipReader` per clip** — one demux feeding both a random-access
  video cache and a linear audio stream. Rejected: one read head serving a
  jumping video consumer and a linear audio consumer contend for the read
  position, coupling A/V seeking and risking audible breakup on scrub. The
  small win (one file open instead of two) isn't worth the coupling.

## Consequences

- N active clips ⇒ up to N video + N audio demux contexts (only clips active at
  the cursor are open). Acceptable: extra cost is parse/IO, not decode.
- A/V seek independently, which keeps scrub (video-only, jumps freely) cleanly
  decoupled from the linear audio master clock.
