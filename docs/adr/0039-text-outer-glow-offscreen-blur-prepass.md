---
status: accepted
amends: ADR-0037 (builds the "additive offscreen pre-pass for true blur/外发光" seam ADR-0037 reserved but left unbuilt)
---

# 外发光 (text outer glow) is a separable-gaussian offscreen pre-pass, composited under the text inside the Text Pass

## Context

ADR-0037 shipped fill/outline/soft-shadow as nested distance-threshold bands in
one fragment shader and explicitly drew a line: a band can only widen the AA edge
out to the MSDF spread (`kAtlasPad / kAtlasPxEm = 0.125 em`), so *"true
large-radius gaussian blur / 外发光 is explicitly out of v1"* — and named the
future mechanism in advance: *"added as an additive offscreen pre-pass scoped to
that one layer (render that layer's coverage to an offscreen, blur or union it,
composite under the text)."*

剪映级辉光 (neon glow) is exactly that out-of-v1 feature: a bloom that reaches
well past 12.5% of the em. An in-shader band capped at the spread produces only
a tight halo visually indistinguishable from the centred soft shadow we already
have, so it is not worth building. This ADR builds the reserved seam rather than
re-litigating it.

## Decision

**Outer glow is realised as the additive offscreen pre-pass ADR-0037 reserved:
the Text Pass renders the outline silhouette's coverage to an offscreen,
separable-gaussian blurs it, colourises with the glow colour/intensity, and
composites it UNDER the text — between the drop shadow and the outline — all
still inside the one Text Pass output texture (the "one clip = one source
texture" invariant, ADR-0036 §6, is untouched).**

- **Glow parameters are per-TextSpec, em-relative** (ADR-0037 house rule): glow
  `color` (RGBA), `radius` (em fraction, resolution-independent like outline
  width / shadow offset), and `intensity` (an alpha/strength multiplier). Glow
  off (the default) ⇒ the pre-pass is skipped entirely and the texture/shader
  collapse to ADR-0037 behaviour bit-for-bit; no styling test regresses.
- **The blurred silhouette is the OUTLINE silhouette** (`d + outline_t`, the
  same outermost shape the drop shadow uses), so glow hugs the outline outer
  edge when an outline is present and degrades to the fill edge when it is not —
  口径 consistent with shadow.
- **Layer order, bottom→top: background → shadow → glow → outline → fill.** Glow
  is a centred aura that sits above the offset drop shadow and below the text.
- **Glow radius joins BOTH inset layers.** It is added to `compute_ink_insets`
  (the static box must reserve room for the bloom) AND to `compute_anim_extents`
  (a per-glyph-animated glyph that flies out carries its glow without clipping at
  the texture edge). The two reservations still compose by ADDITION, not max
  (ADR-0038: ink vs motion), with glow folded into the ink term.
- **Static text bakes the glow into the ADR-0036 §8 cache** (the cache key gains
  the glow params); **animated text re-runs the pre-pass every frame** on the
  post-anim coverage, so the bloom follows each moving glyph and neighbouring
  glyphs' glows merge naturally — no separate per-glyph glow model. This is the
  same static-cache / per-frame split the animated path already lives under.
- **The blur runs at full output resolution in v1.** A half-resolution
  downsampled blur is the standard optimisation but is an internal detail of the
  pre-pass (the offscreen size never crosses an interface), so it is reserved,
  not built.

## Considered options

- **In-shader bounded glow band (reuse the shadow pass with offset=0, a glow
  colour, widened softness).** Almost free — no new pass, no offscreen.
  Rejected: the MSDF spread caps its reach at ~0.125 em, producing a halo
  visually indistinguishable from the existing centred soft shadow. It does not
  deliver the headline neon bloom, so its only merit (cheapness) buys nothing a
  user can see.
- **Glow as a Compositor-level post effect on the whole Text Clip texture.**
  Would blur the already-composited text (fill bleeding into the glow colour)
  and cannot sit *under* the text. Rejected: glow must be computed from a clean
  silhouette and composited beneath fill/outline, which is intrinsically a
  Text-Pass-internal concern (ADR-0036 §6).

## Consequences

- The Text Pass grows an offscreen FBO + a separable-gaussian blur program
  (two passes, H then V) used only when glow is enabled; the static fast path and
  the no-glow animated path are untouched.
- `compute_ink_insets` / `compute_anim_extents` (core, host-tested) gain a glow
  term — the box math stays pure and testable; the platform layer only binds
  and blurs.
- ADR-0037's reserved "additive offscreen pre-pass" seam is now **built for
  glow**; merged/union outline (the other future use named there) remains
  unbuilt but follows the same pattern when needed.
