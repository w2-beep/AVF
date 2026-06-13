# Effect Track scope=track:<id> (per-track targeting)

> Source: ADR-0010.

## What to build

Add the second Scope value to Effect Track: `track:<id>`, which runs the effect on
**one specific track's** frame *before* it is composited, rather than on the final
composite. This is the per-track effect concept (the old "13f" idea) realised
through the Effect Track scope axis: an effect span targets a single declared
track id, and the Compositor applies the effect pass to that track's picture in
its own render step.

Builds directly on 0017's data model (the `scope` field already exists); this slice
adds the `track:<id>` value and the pre-composite per-track pass.

## Acceptance criteria

- [x] An effect span with `scope = track:<id>` affects only that track's picture,
      leaving other tracks untouched in the composite.
- [x] `global` (0017) and `track:<id>` spans can coexist on the timeline.
- [x] Verifiable on device: a per-track effect (e.g. grayscale one track in a PIP)
      while the other track stays in colour.

## Implementation notes (2026-06-12)

- Scope lives on the SPAN, not the EffectInstance: `EffectSpan.target_track_id`
  (`""` = `global`, non-empty = `track:<id>`). Public surface: a single new
  default-arg `target_track_id` parameter on `Editor::add_effect_span` and
  `NativeEditor.addEffectSpan`. No new public type — reusing the existing
  string-id channel keeps the JNI shape small (one extra `jstring`).
- `Editor::add_effect_span` validates `target_track_id` at add-time against the
  declared track list; to make this work with the demo's add-clips-then-add-fx
  flow, `add_clip` now auto-declares the clip's track as Video at add-time too
  (it previously only auto-declared at `prepare()`). `prepare()`'s walk of the
  clip list to backfill missing track ids is now a no-op for the same path,
  preserved for back-compat.
- The Compositor splits the work in two:
  - **Multi-track**: `composite()` runs the per-track scope INSIDE the bottom-
    up blit loop — `apply_track_scoped_effect()` redirects `frames[i].texture`
    through `apply_effect()`, then `bind_for_blend()` re-enters the composite
    FB before the actual `blit_2d`. The single shared `effect_tex_` is fine
    because each per-track output is consumed by its blit before the next
    track touches it. Global scope still runs on the final accumulator via
    `maybe_apply_effect()` after the loop.
  - **Single-track fast path** (`get_frame_at` / `advance_next` / `step_*` /
    `sample_composite` size==1): `composite()` is bypassed, so the new
    `apply_effects_single_track()` helper applies per-track-then-global on the
    track's frame directly.
- 0018 picks the FIRST matching span per track per timeline-time; stacking
  multiple track-scoped effects on one track at one moment is a future
  ping-pong-texture increment.

## Blocked by

- 0017 (Effect Track global span)
