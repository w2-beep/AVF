---
status: accepted
amends: ADR-0011 (decode-ahead bound + sampling), ADR-0017 (Scrub Cache under uniform Speed)
---

# Preview decode-ahead, sampling and Scrub Cache are measured in timeline-time, not frame count

## Context

ADR-0011 sized the per-track decode-ahead ring in **frames** ("~16 ahead, ≤24
total") and ADR-0011's hold-last sampling, plus the Compositor's exact-vs-proxy
decision, used a fixed **200ms** timeline tolerance. The Scrub Cache fill density
(ADR-0015) and its distance-from-center eviction mapped source→timeline with a
**linear `(src − in)`** shortcut. All four assume one decoded frame ≈ one fixed
slice of timeline — true only at Speed 1.0.

Under per-clip Speed (ADR-0017) ring frames are timeline-stamped, so they pack
denser as Speed rises (2× ⇒ ~16ms apart in timeline) and sparser as it falls
(0.1× ⇒ ~330ms apart). That broke playback at Speed ≠ 1:

- **2× froze the video while audio played.** The 16-ahead cap is ~256ms of
  timeline at 2×, so the ring hit the 24-frame cap *before* the ahead-cap. The
  ring-full gate stopped decode; eviction only ran inside `push_frame`; no push
  ⇒ no eviction ⇒ the ring stayed full ⇒ the pump self-locked. The Compositor
  then never got a fresh exact frame and held a proxy for the whole play.
- **Slow-mo would mis-classify exact frames as proxies.** At 0.1× consecutive
  distinct frames sit >200ms apart in timeline, so the fixed tolerance flagged
  the correctly-held frame as an underrun and fell back to proxy/hold-last.
- **Scrub Cache density and eviction span were scaled by Speed**, so the
  authored `dense_span`/`dense_interval` no longer meant what they say in
  timeline-time.

## Decision

Measure all four in **timeline-time**, mapping source↔timeline through the
clip's `ClipTimeMap` (ADR-0017), so behaviour is Speed-independent.

- **Decode-ahead depth is a timeline duration (`kAheadNs`, 500ms).** The ring
  frame count (`kRingMaxFrames`, 24) is demoted to a pure memory ceiling: at
  high Speed the ring fills to the cap (buffering as much timeline as fits); at
  low Speed it satisfies `kAheadNs` with fewer frames. Every Speed gets the same
  buffer *depth*.

- **Eviction tracks the playhead, not decode.** `evict_locked()` is called from
  `set_playhead()` as well as `push_frame()`, so a moving playhead frees ring
  slots even while decode is gated. This is the direct cure for the ring-full
  self-lock; without it the time-based depth alone would still wedge at the
  memory cap.

- **Exact-vs-proxy is decided by ring *bracketing*, not a tolerance.** `sample()`
  reports whether `t` falls strictly inside the decoded ring (a frame ≤ t AND a
  frame > t are both resident). Because ring frames are decoded consecutively, a
  bracketed frame IS the exact held frame at any Speed. The full decision is
  `bracketed || reached_eos() || diff <= 200ms`: the EOS escape covers the other
  unbracketed-but-correct case — once the pump has decoded through the end its
  newest frame is the genuine last frame and the correct zero-order hold, and at
  slow Speed that hold can legitimately span >200ms (without the escape the tail
  of the final frame would fall to a low-res proxy even though the full-res frame
  is in the ring). The 200ms tolerance then survives only as the underrun grace
  for an *unbracketed, non-EOS* leading-edge sample.

- **Scrub Cache fill + eviction use the Speed mapping.** `VideoTrack`'s fill
  density, dense-window overlap and reseed distance compute in timeline-time via
  `ClipTimeMap`; `ScrubCache` is handed per-clip `speeds[]` and maps
  `(src − in)/speed`. For uniform Speed (M1) this equals `ClipTimeMap`, so fill
  and eviction share one timeline coordinate.

## Consequences

- Steady-state memory at 1× *drops* (the ring shrinks to ~`kAheadNs` of frames
  instead of a flat 16); only high Speed uses the full 24-frame cap.
- At very high Speed the buffer depth is capped by `kRingMaxFrames` (e.g. ~160ms
  at 5×), and sustained playback there is bounded by raw decoder throughput, not
  by this policy.
- `VideoTrackPump::sample` gained an optional `bool* bracketed` out-param;
  `ScrubCache::set_clip_layout` gained a `speeds[]` argument.

## Scope / non-goals

Speed **curves** (ADR-0017 M2) are not covered: `ScrubCache` takes a single
`speed` per clip, exact only for uniform Speed. A curve needs the full
`ClipTimeMap` handed to the cache — marked with a TODO anchor at the mapping
site. Audio is unaffected (timeline media-time stays 1:1 with wall-clock per
ADR-0017; `master_now_ns` untouched).

## Considered options

- **Bump the frame cap / behind-margin instead.** Rejected: any fixed frame
  count still desyncs from timeline at some Speed and re-introduces the
  ring-full vs ahead-cap race; the depth must be expressed in time.
- **Make the exact tolerance Speed-scaled.** Rejected: the Compositor would have
  to know each track's local frame spacing; ring bracketing answers the real
  question ("is t inside decoded coverage?") directly and exactly.
- **Hand the full `ClipTimeMap` to `ScrubCache` now.** Deferred to M2 with speed
  curves; passing a per-clip `speed` is exact for the shipping uniform-Speed
  scope and keeps the cache free of the `ClipTimeMap` dependency.
