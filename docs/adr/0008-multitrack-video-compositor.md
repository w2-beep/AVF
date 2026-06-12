---
status: proposed
---

# Multi-track video realizes the ADR-0003 pull tree: VideoTrack clip-activation + Compositor blend

## Context

ADR-0004 scoped single-track preview onto one streaming `VideoTrackSource`. Multi-clip
and multi-track preview/export need the interior of the ADR-0003 pull tree that
was deferred: a **VideoTrack** that sequences clips, and a **Compositor** that blends
active tracks at a timeline-time T. Each clip owns its own `VideoTrackSource` (its own
demux + MediaCodec decoder), and hardware decoder instances are a scarce,
device-limited resource.

## Decision

Build the interior of the by-time pull tree (ADR-0003) for video:

- **Clip data model.** A clip is `{source_uri, source_in, source_out,
  timeline_start, effects}` (matching the CONTEXT.md glossary). It occupies
  `[timeline_start, timeline_start + (source_out - source_in))` on its track;
  timeline→source map is `source_T = source_in + (timeline_T - timeline_start)`.
  Tracks hold **non-overlapping** clips (overlap is reserved for a future
  explicit Transition concept, not implied by overlapping clips); gaps are
  allowed and render as a transparent/black contribution.

- **VideoTrack clip-activation with a bounded decoder budget.** A `VideoTrack` owns its
  ordered clips and keeps **at most ~2 `VideoTrackSource`s open** — the active clip
  plus a **prefetched next clip** prerolled to its `source_in` before the
  boundary, so playback crosses clip boundaries seamlessly. Seeking opens the
  clip covering T and closes far ones; the active set stays ≤2 per track. This
  bounds MediaCodec usage to ~2 × tracks (a known constraint with many tracks).

- **Compositor blend.** The `Compositor` is the pull-tree root: it pulls one
  frame from each active track at T and composites top-down with **z-order =
  track order** (later track on top), **"over" blending with a per-clip
  opacity** (default 1.0). A track with a gap at T contributes nothing
  (transparent) and lower tracks show through. Each track's frame runs its
  existing 2D-rooted effect chain (ADR-0004) first, then composites into an FBO;
  the sink presents the composite. Per-pixel source alpha and Transitions are
  deferred.

For a single track / single clip the Compositor is a pass-through over one
`VideoTrackSource`, so it can be introduced as a pure refactor before multi-clip.

## Considered options

- **Open every clip's VideoTrackSource up front.** Rejected: N clips = N MediaCodec
  instances, which exhausts the device's hardware decoder pool.
- **One VideoTrackSource re-opened per clip at each boundary.** Rejected: an
  open+seek hitch at every boundary, not seamless for preview.
- **Topmost-active-track-wins (no blend).** Rejected as the target: cannot do
  overlays / opacity; "over + opacity" is barely more and is actually useful.
- **Explicit per-clip z value.** Rejected for now: track order is a simpler,
  glossary-aligned z source; add explicit z only if needed.

## Consequences

- `ClipDescriptor` grows `source_in` / `source_out` / `timeline_start`
  (replacing the overloaded `t_start` / `t_end`); JNI / Kotlin / demo follow.
- The blocking `get_frame_at` at the Compositor root cascades to each active
  VideoTrack/VideoTrackSource (ADR-0003); it runs on the timeline worker, never the UI.
- Decoder budget couples to the audio activation budget (ADR-0007); both cap the
  open per-clip sources near a boundary.
