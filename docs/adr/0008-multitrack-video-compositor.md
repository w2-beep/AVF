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

  - **Amendment (warm-source retention).** The ≤2 budget assumed forward motion:
    crossing a boundary retires the old clip's source and (once its textures
    leave the pump ring) destroys it. Backward stepping / scrubbing across a
    boundary then pays a **cold reopen + keyframe re-decode** every step, because
    the idle forward decode-ahead (ADR-0011/0018) streams past the boundary and
    retires the clip the user is still stepping within. This is acute at a
    Transition (ADR-0029): the outgoing clip is reopened on *every* backward step
    in the window (~280ms/step measured). Fix: keep the **`kWarmRetainedSources`
    most-recently-retired sources OPEN and revivable** (keyed by clip index),
    surviving GC. `activate()`/`prefetch()` revive from this warm pool instead of
    reopening — no codec open, and the source's `GlFrameCache` is usually still
    hot so the decode is skipped too. This raises the ceiling to **~3
    `VideoTrackSource`s per track** (active + prefetched-next + 1 warm-retained),
    i.e. **~3 × tracks** MediaCodec instances. The extra slot only materialises
    when a clip exists *after* the boundary (otherwise the prefetch slot is empty
    and the open count stays at 2).

    `kWarmRetainedSources = 1` suffices because near a Transition the active clip
    ping-pongs between the seek/live (outgoing) side and the incoming side that
    the idle forward decode-ahead (`do_warm`) streams into when its ~500ms fill
    crosses the boundary — but at any instant only ONE of the two is non-active,
    so a single warm slot always holds exactly the one the next step revives.
    This hinges on retire/revival keying off the source's **true clip index**
    (`active_src_ci_`), not `active_ci`: a gap (`get_frame_at`) or clip-end
    (`advance_next`) transiently forces `active_ci` to -1 while `active_src` still
    holds the just-ended clip, so keying off `active_ci` mis-tagged the retired
    source as a gap (ci<0) — it was then neither revivable nor warm-retained, and
    got GC'd, which is what made the outgoing clip cold-reopen on *every* step.
    GL safety is unchanged: retired sources whose textures are still
    ring-referenced are never destroyed (reviving never tears down); the warm
    slot only delays destruction of a *GL-safe* source.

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
  open per-clip sources near a boundary. The warm-source amendment raises the
  video cap to ~3 × tracks; audio (ADR-0007) is unchanged at ~2 unless it adopts
  the same retention. Revisit `kWarmRetainedSources` if many-track projects hit
  the hardware decoder ceiling.
