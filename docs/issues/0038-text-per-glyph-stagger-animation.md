# 0038 — Per-glyph stagger animation (Text Pass internal)

Type: AFK

## Parent

- ADR-0036 §9 (per-glyph animation v1 = Property Curves + a Text-Pass-internal
  stagger).
- ADR-0038 (Text Pass output texture carries a `base_rect`; composite fits the
  base_rect, animation margin overdraws outside Layout).

## What to build

The first 文字动画 slice: per-glyph animation realised inside the Text Pass
as a phase-shifted application of a clip's `TextAnim` curves, ordered by
stagger index, so a single fade/scale/translate/rotation curve becomes a
"字一个个蹦出来" entrance. (The 剪映 *花字* preset style library — gradient /
multi-outline / textured fills — is a separate, later feature; see the deferred
section below.)

**No animation DSL.** Reuse the Property Curve / Keyframe value type and the
ADR-0033 clip-relative-time evaluator that already drive the clip's whole-block
transform/opacity (ADR-0034). The new surface is one nested struct on the
Clip:

- **`TextAnim` on `ClipDescriptor`**, parallel to `TextSpec` and orthogonal to
  the existing whole-block curves. Channels: `opacity`, `scale`, `translate_x`
  / `translate_y` (em-relative), `rotation` (degrees clockwise), plus a single
  `stagger_step` (seconds per character).
- **Per-glyph local time**: `glyph_local_t_i = clip_relative_t − stagger_index_i
  × stagger_step`. `stagger_index_i` counts every visible character including
  spaces; `\n` does not advance the index. The curve's first/last-Keyframe
  clamp expresses "before/after the animation" naturally, so no separate
  window field is needed.
- **Pivot** for per-glyph scale and rotation is the **glyph visual centre**.
- **Texture sizing** follows ADR-0038: the Text Pass output texture is
  `base_rect + anim_margin` on each side; `anim_margin` is computed in core
  (`compute_anim_extents`) from the curve keyframe value ranges. Empty
  `TextAnim` ⇒ `anim_margin = 0`, and the ADR-0036 §8 static cache fast path
  is unchanged.
- **Frame builder in core**: `compute_anim_frame(TextAnim, clip_relative_t,
  TextLayout)` returns a `TextAnimFrame { per_glyph: [{ opacity, affine }] }`,
  host-testable. The Text Pass GL layer only binds the per-glyph alpha + 2D
  affine to the existing per-quad draw.

## Acceptance criteria

- [ ] A demo Text Clip with an entrance `TextAnim` (e.g. opacity 0→1 + scale
      0.3→1) animates glyph-by-glyph in stagger-index order, not the block as
      a whole.
- [ ] **`stagger_step = 0` ⇒ every glyph receives the same local time, so all
      glyphs animate in lockstep inside the Text Pass — the per-glyph and
      same-phase paths share one machinery.** This is the *Text-Pass-internal*
      whole-block animation; it is NOT the same thing as ADR-0034's
      composite-time Layout transform, which continues to animate the whole
      Text Clip's blit and can be applied independently and additively.
- [ ] Empty `TextAnim` ⇒ Text Pass uses the existing static cache (ADR-0036
      §8); every static-text test from issues 0034 / 0036 / 0037 stays green
      with zero churn.
- [ ] Per-glyph quads stay internal to the Text Pass — no glyph Render Nodes
      enter the FramePlan; one Text Clip still yields one source texture.
- [ ] `compute_anim_extents` is host-tested against curve keyframe value
      ranges: per-side overflow under scale (half-diagonal), rotation, and
      translate; zero anim ⇒ zero margin ⇒ `base_rect` equals the full
      texture.
- [ ] `compute_anim_frame` is host-tested: a single non-trivial curve produces
      monotonically phase-shifted per-glyph values for `stagger_step > 0` and
      identical values for `stagger_step = 0`; Keyframe before/after clamping
      is preserved for glyphs whose local time lies outside the curve's
      anchored range.
- [ ] Composite fits the Text Pass texture's `base_rect`, not the full texture
      size (ADR-0038); the animation margin sits outside Layout and is
      clipped only by the canvas.
- [ ] The five channels (`opacity`, `scale`, `translate_x` / `translate_y`,
      `rotation`) compose around the glyph visual centre with `pivot → scale →
      rotate → translate` order (the ADR-0034 order, applied per glyph).
- [ ] Preview = Export for a per-glyph-animated Text Clip.
- [ ] Demo exposes 2–3 hard-coded animation presets (e.g. 打字机 / 弹入 /
      波浪) via a Spinner; a keyframe-editing UI is **out of scope** and left
      to a later 花字 preset library.
- [ ] Unit tests + scenario tests stay green.

## Blocked by

- 0034 (text spine), 0036 (text styling: Text Pass styled-text infrastructure
  that the per-glyph path renders on top of), 0037 (Text Clip parity: the
  whole-block Property Curve path proved end-to-end, so the orthogonal
  TextAnim path can stack on it).

## Out of scope (deferred)

- **Outgoing-direction stagger reversal** (剪映's "末字最先消失" variant). v1
  carries one `stagger_step` shared across channels and direction; revisit
  when the 花字 preset library lands.
- **Animation curve DSL / preset UI**. Demo uses 2–3 hard-coded presets.
- **True large-radius glow / outer-glow blur during animation** (ADR-0037
  consequence: deferred).
- **Outline / shadow / background ink margin merging with anim margin.** They
  remain inside `base_rect` (i.e. inside Layout) as today.
