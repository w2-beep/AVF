# Transitions: boundary-straddling, no-ripple, frozen-frame fill

Status: proposed (design only — not yet implemented)

## Context

A Transition blends two adjacent clips on the same video track at their shared
boundary (a dissolve, wipe, etc.). The Render Plan IR (ADR-0016) already reserved
`TrackRenderItem.clips >= 2` "during a Transition", and the render-plan synthesis
policy was lifted to a host-testable core Module (`core/render_plan_synth`), so the
groundwork exists. This ADR fixes the *authoring + timing model* — the part that
is hard to reverse and is genuinely surprising — before any code lands.

The model was chosen to match what CapCut/剪映 actually does, verified by hands-on
testing (web docs were too vague on frame-level behaviour to rely on).

## Decision

A Transition is a first-class object attached to the boundary between two
adjacent, abutting clips on one track. It carries a `kind` and a `duration` D.

**The timeline does NOT ripple.** Adding a Transition moves, trims, and shifts
nothing; the boundary stays at its time `T0` and the track's total length is
unchanged. Instead, the Transition opens a window `[T0 - D/2, T0 + D/2]` that
straddles the boundary, D/2 on each side. Within the window the track contributes
two pictures, but only ONE plays real frames at a time — the other is pinned to a
frozen boundary frame:

```
            window = [T0 - D/2, T0 + D/2]          (D = e.g. 5s → 2.5s + 2.5s)
   ... A real ──────────────┊────────────── B real ...
                 lead-in half │ lag half
   outgoing(A): real frames   │ FROZEN on its LAST frame
   incoming(B): FROZEN on its │ real frames
                FIRST frame   │
   progress p:   0 ───────── 0.5 ───────── 1     (p = (t - (T0-D/2)) / D)
                              T0 (boundary)
```

- **Lead-in half** `[T0-D/2, T0)`: A plays its real tail; B is pinned to its
  first frame (frozen). The Transition's rule animates with `p` rising 0 → 0.5.
- **Lag half** `[T0, T0+D/2)`: B plays its real head; A is pinned to its last
  frame (frozen). `p` rises 0.5 → 1.
- The pairing is symmetric: across the whole window both clips are present as
  ClipRenderItems, and the `frozen` flag flips at `T0`.

**Audio is unchanged and hard-cuts at `T0`.** Because placements never overlap
(no ripple), the audio active-clip logic already cuts at the boundary: A's audio
plays to `T0`, B's from `T0`, no mixing. A Transition is a *picture* concept and
does not itself crossfade audio. Smooth audio is a separate, future per-clip
audio fade feature.

**Progress is computed in core; blending is GL in the executor.** Extending the
ADR-0016 split: `core/render_plan_synth` decides, per frame, that a track is in a
Transition window, which two clips contribute, which is frozen (and to its first
or last frame), and the scalar progress `p ∈ [0,1]` + the `kind`. The Android
executor pulls the live frame and the (cached) frozen boundary frame, renders both
into the track-scoped FBO, and blends them by `kind + p`. Core stays kind-agnostic
(every kind derives from the same `p`), so it remains host-testable; adding a new
transition kind is one new shader in the executor, no core change.

**v1 ships `Dissolve` only.** (Assumption — override if a richer set is wanted.)
`Dissolve` is `lerp(live_or_frozen_A, live_or_frozen_B, p)`. The architecture
admits `Wipe*`, `Slide*`, `Fade-through-black/white`, etc. as additional
`TransitionKind`s later without touching core.

### Authoring API (shape)

```cpp
enum class TransitionKind { Dissolve /*, WipeLeft, ... (future) */ };

// Between clip `after_clip_index` (outgoing) and the next clip on `track_id`
// (incoming). The two clips must abut (A.timeline_end == B.timeline_start);
// a gap is rejected. D is clamped to 2 * min(len(A), len(B)), and further so two
// adjacent Transitions on one clip cannot overlap (each eats D/2 of that clip).
Result<void> add_transition(const std::string& track_id,
                            std::size_t after_clip_index,
                            TransitionKind kind, ClockTime duration);
```

## Considered alternatives

- **Ripple-consume (rejected).** Adding a Transition overlaps the two clips by D
  (the later clip and everything after ripple earlier), shrinking total length by
  D, and both clips play their real overlapping content blended. This was the
  initial design, but hands-on testing showed 剪映 does NOT do this: total length
  is preserved and the incoming clip is frozen on its first frame during the
  lead-in. Ripple-consume also forces re-rippling downstream clips on every
  edit, makes two real decoders run simultaneously per track, and would force an
  audio-overlap decision. The frozen-frame model avoids all three.
- **Separate transition track (rejected).** Model the Transition like an Effect
  Track span on its own track. Rejected: a Transition is intrinsically about two
  specific neighbouring clips on ONE track, not a free-floating time range.

## Consequences

- **No-overlap invariant stays.** `validate_timeline_clips` keeps rejecting
  same-track placement overlap; Transitions do not relax it. The only thing that
  "straddles" the boundary is video synthesis borrowing a frozen neighbour frame.
- **Audio path untouched.** `audio_track.cc` needs no change — a real win of the
  no-ripple choice.
- **Core change is additive + host-testable.** `core/render_plan_synth` grows a
  per-track Transition descriptor (two clip picks, freeze edges, kind, progress);
  `tests/test_render_plan_synth.cc` covers window math, the freeze flip at `T0`,
  progress endpoints, and the short-clip clamp.
- **Executor learns one case.** The track-scoped FBO render already sketched in
  `render_plan.h` renders two clips then blends by `kind + p`.
- **Frozen-frame pull is the main implementation cost.** A track's pull pipeline
  sequences clips one at a time; during the window it must also supply the
  neighbour's boundary frame. Since that frame is static, decode it once on
  entering the window and hold the texture (cache), rather than running a second
  live decoder.
- **Export parity.** Like Effect Track spans (which export previously dropped),
  Transitions must be carried to `ExportSession` so the exported mp4 matches
  preview. Build this into the export seam from the start.
- **Degenerate cases.** D = 0 is just an ordinary cut (no Transition). If a
  required source frame is unavailable (decode failure / black), the window
  degrades to showing the live clip only rather than dropping the track.
```

## Implementation status (landed)

- **Authoring.** `Editor::add_transition(track_id, after_clip_index, kind,
  duration)` stashes a descriptor; full adjacency/abut/fit validation is in
  `core/timeline_validate.cc::validate_timeline_transitions` (host-tested,
  Speed-aware via `PlacedClipMap`), run from `build_timeline_inputs` so both
  `prepare()` and `start_export()` reject malformed transitions before any graph
  is built. `TransitionKind` lives in `core/transition.h`, shared by the public
  API and the synthesis core so the enum is spelled once.
- **Synthesis.** `synthesise_render_plan` takes the transitions and, inside a
  window, returns a `TrackPick` carrying the live clip, the frozen partner clip,
  `FreezeEdge`, kind and scalar progress `p`. The Compositor resolves authored
  `track_id` → z-order index in `synthesise_plan`.
- **Frozen frame ownership & the no-stall guarantee.** The realtime composite
  path (`sample_composite` for play / seek / step) MUST NOT decode — it is a
  non-blocking ring + Scrub-Cache read by contract — so the frozen boundary
  frame can never be decoded on demand inside synthesis. Instead the Compositor
  **prewarms** every Transition's static boundary frames once, at a non-realtime
  point, into Compositor-owned GL textures:
  - `Compositor::prewarm_transitions()` decodes each needed edge frame (incoming
    `source_in`, outgoing `source_out`) with a throwaway `VideoTrackSource` and
    snapshots it via `CompositorFbo::copy_to_owned` into a texture the FBO owns
    for the session. The throwaway source is destroyed immediately; the snapshot
    survives (a `CachedFrame`'s `texture_lease` does NOT outlive its source — the
    source's `GlFrameCache` teardown deletes the GL texture — hence the copy).
  - It runs **before** the first presented frame: folded into `start_pumps()`
    (preview, on the timeline worker while the `VideoTrack`s are still owned
    there) and before the `advance_to` loop (export). Blocking there is fine —
    it is one-time setup, not playback.
  - `fetch_frozen_frame` is then a pure, non-blocking cache lookup keyed by
    `(track_index, clip_index, first_edge)`. A miss degrades to a hard cut
    (render the live clip only), never a stall. This makes play / seek / step /
    export all read the same prewarmed snapshots with zero decode on the
    composite thread.
  - The cache is dropped when the FBO is rebuilt (a Project Resolution change
    destroys its GL context and the snapshots with it); transitions degrade to a
    hard cut until re-prepared. Rare and acceptable; never a stall.
- **Executor.** The dissolve renders the pair into a dedicated, canvas-sized
  transition target over transparent black (NOT straight into the accumulator —
  that would leak the lower tracks into the mix), then composites the unified
  opaque result. It is split into `transition_begin / blit / resume / end` on
  `CompositorFbo` so the executor can run each clip's effect chain between blits;
  this avoids the `effect_tex_` ping-pong aliasing that a render-both-then-mix
  would hit when BOTH clips carry Clip Effects. Dissolve weight: outgoing drawn
  as the full base, incoming blended "over" at `opacity * p`, giving
  `out*(1-p) + in*p` for opaque clips. v1 ships `Dissolve` only.
- **Export parity.** `ExportSession::set_transitions` mirrors `set_effect_spans`;
  `Editor::start_export` forwards `build_transitions()` so the mp4 dissolves
  identically to preview.
- **Known v1 limitations.** A transition track composites its mixed result at
  opacity 1 (per-clip opacity folds into the dissolve), so a partially
  transparent transition does not show lower tracks through the blended region;
  clips with differing layouts blend within their own aspect-fitted rects rather
  than a single shared rect. Both are acceptable for the 剪映-style full-screen
  case and tracked for a later pass.
