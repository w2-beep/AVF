# Keyframe animation: per-property source-time Property Curves

Status: accepted — Opacity + Gain implemented; transform channels (Scale /
TranslateX / TranslateY / Rotation) added in the follow-on slice (see ADR-0034
for the geometry mechanism and the "Update" section below for the channels).

## Context

剪映/CapCut's signature motion features (推拉/Ken Burns, fade in/out, volume
envelopes, animated filter intensity) are all the same mechanism: a clip
property that **varies over time** instead of holding one value. AVF today carries
those properties — `opacity`, `gain`, the `dst_rect` Layout, Effect parameters —
as per-clip *constants*: the Compositor reads `sc.opacity = clip.opacity` once per
frame in `synthesise_render_plan`, and AudioTrack multiplies a whole block by a
constant `gain` in `stamp_active`.

The repo already has a precedent for "a clip property as a function of time":
**Speed Curve** (ADR-0017, CONTEXT: *Speed Curve*) expresses Speed as a function
of *source-time*, with uniform Speed as the degenerate constant case, evaluated by
both Compositor and Mixer through one pure source-time table. Keyframe animation is
the same idea generalised to the *value* properties.

## Decision

**Introduce a generic `Property Curve` — a clip property expressed as a function
of source-time, built from `Keyframe` anchors — and animate the per-clip constants
through it.** Uniform (zero/one Keyframe) is the degenerate constant case, so a
clip with no Keyframes is byte-identical to today.

Seven decisions pin the design:

1. **Generalise the Speed Curve paradigm, don't fork a parallel system (A).** Each
   animatable property is a `Property Curve` made of `Keyframe`s; no Keyframes =
   the existing scalar field. Speed Curve stays a *distinct* concept — it **defines**
   the time map, whereas a Property Curve is **driven by** it (read at the mapped
   source-time) — but both share the underlying pure source-time evaluation type.
   (CONTEXT: *Property Curve*, *Keyframe*.)

2. **Keyframes are anchored to source-time, like Speed Curve.** A Keyframe is a
   `(source-time, value)` pair. Anchoring on the source axis makes Keyframes stick
   to source content for free under trim (head-trimmed Keyframes fall outside the
   window — 剪映 behaviour), Speed (Keyframes scale with the clip but stay on the
   same content frame), and Reverse (see #7). The rejected alternative —
   clip-relative timeline-time — is simpler to evaluate but drifts under
   trim/Speed and does not reverse with content, unlike 剪映.

3. **Linear interpolation + clamped boundaries for MVP; per-segment interpolation
   kind reserved in the core type.** Between consecutive Keyframes the value is
   linear; before the first / after the last it is held constant (clamped). The
   pure evaluator carries a per-segment interpolation-kind field defaulting to
   linear, so ease/bezier is a later pure-data extension with no interface change.
   Step/hold is not a separate kind (two close Keyframes emulate it).

4. **Scalar value model; vecN = N scalar Property Curves; MVP = `opacity` + `gain`,
   transform deferred.** The core evaluator maps source-time → one `float`;
   position (vec2) / color (vec4) become several scalar curves at the adapter edge.
   The first vertical slice animates `opacity` (video) and `gain` (audio) — pure
   scalars needing **no** Layout change — proving core eval + Compositor + Mixer +
   export parity end to end. Animated transform (translate/scale/rotation) is the
   next slice and requires extending Layout from a dst-rect to an affine transform
   (its own decision); Effect-param and rotation animation come later.

5. **Authoring is declarative on `ClipDescriptor`, via a channel-tagged curve
   list.** A `std::vector<PropertyCurve>` (each tagged with an `AnimChannel` enum:
   `Opacity`, `Gain`, later `TranslateX/Y`, `Scale`, `Rotation`, an Effect-param
   variant) rides along with the clip at `add_clip`, matching the existing
   build-then-`prepare()` grain. No imperative `add_keyframe` and no clip handle is
   introduced. The 剪映 "park playhead → drop a diamond" UX is reproduced in the
   host/Demo by collecting Keyframes into the clip spec and re-preparing — matching
   CapCut's *result*, not its live edit. Live keyframe editing on a *prepared*
   timeline needs a mutable-timeline substrate (a separate, larger feature); the
   declarative storage here does not preclude it (it would mutate the same list).

6. **Sampling granularity: video per-frame, audio per-block linear ramp.**
   `synthesise_render_plan` evaluates the opacity curve once per composite frame
   (already per-grid-time). For audio, a whole-block constant gain would step at
   block boundaries (zipper noise), so a new pure `audio_apply_gain_ramp(src, dst,
   n, gain0, gain1)` ramps within the block, with `gain0`/`gain1` evaluated at the
   block's start/end **source-times** (mapped through `ClipTimeMap`, consistent
   with #2). Mirrors the existing per-frame declick ramp precedent.

7. **Reverse mirrors Keyframes on the source axis, reusing the trim's D.** A
   reversed clip plays the forward reversed rendition with the trim mirrored
   (`mirror_reversed_trim`, ADR-0031). At `prepare()` each Keyframe's source-time
   is mirrored by the same `s → D - s` (new pure helper in `reverse_trim_mirror`,
   sharing the trim's D so trim and Keyframes never drift apart). Downstream it is
   an ordinary forward clip; a fade authored on content [1s,5s] reverses with the
   content (becomes a timeline fade-out), matching 剪映's content-anchored
   Keyframes.

## Consequences

- **Backward compatibility is structural, not by convention.** A clip with no
  Property Curves uses its scalar fields verbatim — the degenerate constant curve
  — so existing timelines render unchanged.

- **`synthesise_render_plan` gains a source-time argument per clip.** It already
  has the `PlacedClipMap` to map timeline→source; opacity (and later transform)
  evaluation hooks there, keeping Preview/Export frame-identical by construction.

- **Transitions and Freeze fall out for free.** A clip pinned to its frozen
  boundary frame during a Transition evaluates the curve at that frozen
  source-time; a Freeze clip has a constant source-time, so any curve degenerates
  to a constant across its span (no animation across a Freeze) — both expected.

- **Transform is a known follow-on, not in this slice.** The `Layout` → affine
  upgrade (with anchor/pivot) that animated position/scale/rotation needs is
  called out by CONTEXT: *Layout* and deferred deliberately to keep the first
  slice to pure scalars.

## Update — transform channels (Scale / TranslateX / TranslateY / Rotation)

The follow-on slice promised in decision #4 and the Consequences. It adds four
new scalar `AnimChannel`s, animated through the *same* Property Curve machinery
(source-time anchored, linear+clamped, mirrored under Reverse) — no change to the
curve type, the evaluation grain, or the authoring shape. Each new channel has a
matching scalar fallback field on `ClipDescriptor` (`scale = 1`, `translate_x =
0`, `translate_y = 0`, `rotation_deg = 0`), all identity by default, so existing
timelines stay byte-identical.

| Channel | Units / sign | Static fallback |
|---|---|---|
| `Scale` | multiplier; `1.0` = aspect-fitted size; about the fitted box centre | `scale` |
| `TranslateX` | canvas-normalised fraction; `1.0` = full canvas width; **right +** | `translate_x` |
| `TranslateY` | canvas-normalised fraction; `1.0` = full canvas height; **down +** (Layout top-left convention) | `translate_y` |
| `Rotation` | degrees; **clockwise +** | `rotation_deg` |

Three points specific to transform (the geometry itself is ADR-0034):

- **Evaluated in `synthesise_render_plan`, like Opacity.** The four curves ride
  on `SynthClip`; synth resolves them at the clip's source-time (live clip, or a
  frozen Transition partner at its boundary) into four scalars on `TrackPick`.
  The Compositor adapter feeds those scalars + `dst_rect` + source/canvas dims to
  the pure-core transform (ADR-0034) to get the model matrix. Source-time is
  evaluated in one tested place; the geometry math stays pure.

- **Reverse reuses `mirror_property_curve` unchanged.** Only the source-time
  anchor mirrors (`s → D − s`); the *values* are untouched — the position/angle
  at a given source frame is the same content whether played forward or back, so
  no negation of `tx`/`rotation`.

- **No audio analog.** Transform is video-only; the Mixer path is unaffected.

## Update — still clips evaluate curves in clip-relative timeline-time (ADR-0036)

Decision #2 anchors Keyframes to *source-time* so they stick to content. The
Consequences then noted a **still clip** (Freeze, ADR-0032; Text Clip, ADR-0036)
"degenerates to a constant across its span (no animation)" because its source-time
is constant. That was acceptable for Freeze but is wrong for Text Clips, whose
whole point is 花字-style entrance/exit animation (fade / fly-in / scale-pop /
rotate). So:

- **A still clip's curves are evaluated in clip-relative TIMELINE-time**
  (`grid_t − timeline_start`), not source-time. An ordinary media clip is
  unchanged (source-time, so animation sticks to content and mirrors under
  Reverse). A still has no meaningful source axis, so timeline-relative is the
  only axis on which its Keyframes can mean anything — and it makes a `[0, dur)`
  curve play across the placed span.

- **One flag, evaluated in one place.** `SynthClip::is_still` selects the
  evaluation axis inside `synthesise_render_plan` (the single tested site that
  already resolves Opacity + the four transform channels); the Compositor adapter
  sets it from `TrackClip::is_still()`. No new curve type, authoring shape, or
  per-channel special-casing.

- **This fixes Freeze too.** Freeze Keyframe animation was inert under the
  original rule; it now animates across the Freeze span by the same change —
  intended, not a regression (a Freeze with no curves is byte-identical).

- **Authoring grain for stills.** A still's Keyframe `(t, value)` reads `t` as
  clip-relative timeline-time in `[0, still_duration)`. Reverse is a no-op for a
  still (it has no forward/back content axis), so `mirror_property_curve` is not
  applied to stills.
