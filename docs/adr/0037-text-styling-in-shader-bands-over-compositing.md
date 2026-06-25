---
status: proposed
amends: ADR-0036 (the Text Pass fill draw was single-colour GL_MAX; styling makes it multi-colour in-shader OVER)
---

# Text styling: outline/shadow as in-shader MSDF threshold bands, composited OVER

## Context

ADR-0036 decided that MSDF makes 描边/阴影/发光 "cheap GPU threshold bands" from
the same Glyph Atlas (no re-raster). It did not pin down *how* the multi-colour
result is composited. The fill-only Text Pass that shipped with the text spine
(issue 0034) draws each glyph quad as a single colour and blends overlapping
quads with `glBlendEquation(GL_MAX)` on premultiplied output — its own shader
comment says this is "correct for **single-colour** fill".

That single-colour assumption breaks the moment outline and shadow arrive: they
are *different colours* from the fill, and `GL_MAX` of two different colours is
meaningless. So issue 0036 (outline/shadow/background/alignment/spacing) forces a
decision on the compositing model before any styling code is written.

A second fact constrains the choice. The white-seam bug fought during the spine
work (faint vertical lines between glyphs) was **not** caused by overlapping
anti-aliased quad tails summing — the host repro showed `GL_MAX` vs `OVER` made
no visible difference. The real fix was the 1px transparent **gutter** between
atlas cells (`glyph_atlas.cc` `kGutter`, with a regression test). `GL_MAX` was
kept only as "more correct", not because it was load-bearing.

## Decision

**v1 styling computes fill + outline + soft-shadow as nested distance-threshold
bands inside a single Text Pass fragment shader, outputs one premultiplied
colour per glyph, and composites glyph quads with ordinary `OVER`
(`GL_FUNC_ADD`, `SRC=1, DST=1-SRC_ALPHA`). The `GL_MAX` blend is dropped.**

- One atlas sample per fragment yields the signed distance `d = median(rgb)-0.5`.
  From it the shader derives three coverages via `smoothstep` bands — shadow
  (distance offset by the shadow vector, widened for a bounded soft edge),
  outline (a band straddling the edge out to the outline width), and fill
  (`d > 0`) — and composites them shadow-under-outline-under-fill into a single
  premultiplied output. No second rasterization of the glyphs.
- Overlapping glyph quads (each carries the `2*pad` spread border) blend with
  `OVER`. The atlas gutter — the proven seam fix — keeps this seam-free; `GL_MAX`
  is unnecessary and would forbid multi-colour layers.
- **Shadow is a bounded distance-band soft shadow** (offset + smoothstep
  softness), limited by the atlas spread (`kAtlasPad`). **True large-radius
  gaussian blur / outer glow is explicitly out of v1.**
- **Styling fields are per-TextSpec (whole block), not per-glyph.** Per-glyph
  花字 (issue 0038) is a separate concern that rides on per-glyph quad
  parameters, orthogonal to this layer model.

When a future feature genuinely needs a coverage buffer — **true blurred
shadow/外发光**, or **merged/union outline around the whole text silhouette** —
it is added as an *additive* offscreen pre-pass scoped to that one layer (render
that layer's coverage to an offscreen, blur or union it, composite under the
text). The in-shader fill/outline path is not reworked to get there.

## Considered options

- **Multi-pass per-layer coverage buffers (render each layer's coverage with
  `GL_MAX` to an R8 offscreen, colourise, then `OVER` the coloured layers).**
  Fully preserves the MAX self-overlap guarantee per layer *and* allows
  different colours per layer; it is also the natural home for blur and union
  outline. Rejected as the v1 baseline because its only exclusive wins (true
  blur, union outline) are not v1 features and can be bolted on later as
  targeted pre-passes, while it actively *hurts* the headline future feature:
  per-glyph 花字 animation needs each glyph to carry its own colour/transform and
  to occlude its neighbours when they slide over each other — a per-layer `MAX`
  merge fuses animated glyphs instead of stacking them, and batching a whole
  layer makes per-glyph variation harder. In-shader OVER is the better substrate
  for 花字, not merely the cheaper one.
- **Keep `GL_MAX`.** Impossible once layers are different colours; and it was
  never the actual seam fix (the gutter was).

## Consequences

- The Text Pass fragment shader grows from one fill band to nested
  shadow/outline/fill bands; the draw reverts from `GL_MAX` to `OVER`. The
  gutter regression test remains the guard against the seam returning.
- The output texture must be sized to **ink bounds** = glyph bbox expanded by
  outline width + shadow (offset + soft edge) + background padding, not the
  tight glyph bbox, or styling is clipped.
- Styling magnitudes (outline width, shadow offset/softness, background
  radius/padding, letter spacing) are **em-relative** (fraction of font size) so
  they stay resolution-independent like `TextSpec.size`; line spacing is a
  natural-line-height multiplier; `wrap_width` is canvas-normalised like Layout.
- True blur/glow and merged outline are **unblocked, not built**: each becomes a
  later additive offscreen pre-pass, no churn to the in-shader path.
