---
status: accepted
amends: ADR-0036 (the Text Pass output texture was tightly the styled-text box; per-glyph animation requires growing it)
---

# Text Pass output texture carries a base_rect; composite fits the base_rect, animation margin overdraws outside Layout

## Context

Per-glyph animation (ADR-0036 §9, issue 0038) lets each glyph scale, translate
and rotate inside the Text Pass output texture. With a tight texture sized only
to the static styled-text box, animated glyphs would clip at the texture edge.
Sizing the texture for the worst-case animation extent (over the curves' value
ranges) is the right answer for cache-friendliness, but two interpretations of
"how does composite fit this oversized texture into Layout" produce very
different UX:

1. **Fit the entire texture (text + animation margin) into Layout.** The static
   text appears visibly *shrunk* inside Layout whenever the curves swing wide —
   the margin steals visual space. Bad for 剪映 parity, where animated text
   stays its natural size and "spills" into the canvas.
2. **Tell composite where the static-text sub-rect sits inside the texture, fit
   THAT to Layout, and let the animation margin overdraw outside Layout.** The
   static text stays the same size; animated glyphs may swing outside Layout
   but stop at the canvas — which is exactly what `CONTEXT.Layout` already
   guarantees for the whole-block Layout transform: *"the transformed picture
   is clipped only by the canvas, not by the base rect."*

## Decision

**The Text Pass output texture carries an explicit `base_rect_in_texture` (the
static styled-text box inside the texture); the texture itself is `base_rect +
anim_margin` on each side. The Compositor fits `base_rect` (not the texture
size) into the clip's Layout, so the animation margin sits outside Layout and is
clipped only by the canvas — the same freedom ADR-0034 already grants whole-clip
transforms, extended to per-glyph motion inside the Text Pass.**

- The fit is realised by **pre-expanding the Layout rect**, not by changing
  `clip_model_matrix`. Core `expand_layout_for_base_rect(layout, base_rect,
  tex_w, tex_h)` (in `core/layout_rect`, next to `fit_clip_viewport`) returns
  the enlarged Layout rect that makes `base_rect` land on the original Layout;
  `clip_model_matrix` then consumes that rect with the *full* texture size,
  unchanged. The math (and the "whole texture is the base rect" sentinel) stays
  pure and host-tested in core; the Compositor just calls it. This was chosen
  over teaching `clip_model_matrix` about `base_rect` so the matrix builder
  keeps a single responsibility (aspect-fit + rotate a rect) and the base_rect
  geometry composes as one more normalised-rect transform alongside
  `clamp_dst_rect` / `fit_clip_viewport`.
- `anim_margin` is computed in **host-testable core** by `compute_anim_extents`
  — scan each Property Curve's keyframe value range, derive per-glyph reach
  under scale, rotation (bounded from the angle range, not a blanket diagonal),
  and translate, and take the per-side max across glyphs. Same shape as
  `compute_ink_insets` / `resolve_text_style` (ADR-0037): core decides the box,
  the platform layer only draws. The shipped signature decomposes `TextLayout`
  into the values it actually needs:
  `compute_anim_extents(TextAnim, em_px, tight_w, tight_h, quads)`.
- **Static text (`TextAnim` empty) ⇒ `anim_margin = 0`, `base_rect = full
  texture`.** The ADR-0036 §8 static cache fast path, every existing styling
  test, and the current `clip_model_matrix(... f.width, f.height ...)` call site
  collapse to today's behaviour — no regression.
- Outline / shadow / background ink bounds (ADR-0037) remain *inside* the
  `base_rect`: they are part of the styled text, not animation overdraw. The
  two insets layers compose by addition, not by max, because they reserve
  different kinds of space (ink vs motion).

## Considered options

- **Worst-case-padded texture, fit the texture as-is.** Simpler — no
  `base_rect` plumbing. Rejected: the static text shrinks inside Layout
  whenever the curves swing wide, which breaks 剪映 parity for the headline
  feature.
- **Per-frame tight texture, re-allocated to the current animation extent.**
  Realloc/resize 60× a second is texture churn that defeats the static cache
  *and* the animated path's hot loop. Rejected.
- **Apply per-glyph transforms in the Compositor instead of inside the Text
  Pass.** Violates ADR-0036 §6 ("one clip = one source texture"; per-glyph
  quads are Text-Pass-internal, NOT Render Nodes in the FramePlan).
  Rejected.

## Consequences

- `CachedFrame` (the Text Pass output handle, shared with decoded video) gains
  the base rect as four scalar fields `base_rect_{x,y,w,h}` (px). `base_w == 0
  || base_h == 0` is the sentinel "the whole texture IS the base rect"; decoded
  video and static-text frames leave the defaults (0), so `draw_clip` →
  `expand_layout_for_base_rect` collapses to today's blit bit-for-bit and no
  existing call site changes meaning. `clip_model_matrix` is NOT modified — the
  Compositor expands the Layout rect before calling it (see Decision).
- `compute_anim_extents` joins the core "decide the box" cluster
  (`compute_ink_insets`, `resolve_text_style`), host-tested against curve
  keyframe value ranges. The platform Text Pass becomes a thin GL binder for
  the animated path too.
- Per-glyph 花字 acquires the same visual freedom the whole-clip Layout
  transform already has: motion is clipped by the canvas, not by Layout — so a
  letter can fly in from outside Layout and never abruptly disappear at its
  edge.

## Amendment (jitter fix): fit the base_rect directly, all-float

The original Decision realised the fit by **pre-expanding the Layout rect** and
letting `clip_model_matrix` aspect-fit the *full* texture into it. That is wrong
whenever the clip's dst aspect ≠ the base_rect aspect — which is the normal case
for text, since a 剪映 text clip's dst is a fixed full-width band (`dstW=1,
dstH≈0.18`), not the glyph's aspect. Two failure modes resulted, both observed
as the glyph **jittering** while dragging an outline / glow / shadow-offset
slider:

1. **Aspect coupling.** `clip_model_matrix → fit_clip_viewport → aspect_fit`
   fills the expanded rect exactly only when the dst-pixel aspect equals the
   base_rect aspect; otherwise it letterboxes. As a decoration grows the texture
   **non-uniformly** (outline adds to all sides → aspect drifts toward 1; shadow
   offset adds to one side only), the texture aspect changes every frame, so the
   letterbox scale/offset — and thus the glyph — moves.
2. **Integer staircase.** `aspect_fit` is integer math (`core/aspect_fit.cc`);
   re-fitting an ever-growing texture makes the result jump in ~1px steps even
   when the aspect happens to match.

**Revised decision: for a real base sub-rect, aspect-fit ONLY the base box into
Layout and lay the full texture around it at the same px-per-texel scale, all in
float — never re-fit the whole texture.** `core/clip_transform` gains
`text_base_model_matrix(...)`; `compositor::draw_clip` routes frames with
`base_rect_w/h > 0` (text, static + animated) through it and keeps plain
`clip_model_matrix` for full-texture frames (decoded video / image). Because the
base box size is constant while decorations inflate the texture *outside* it, the
per-texel scale and the glyph's on-screen rect are constant ⇒ no jitter. Verified
by `test_clip_transform.cc` (`TextBaseRectPinnedWhileDecorationsGrow`): growing
the inset 0→137px maps the base box to an identical NDC rect (error 0).
`expand_layout_for_base_rect` is retained only as the now-unused pure-rect helper
/ reference; the live text path no longer calls it.

## Design constraint (invariant)

**A glyph's on-screen size and aspect ratio are an INVARIANT.** No styling or
decoration operation may change them — outline, shadow, glow, background, and
gradient only grow the texture *outside* the `base_rect` and spill toward the
canvas; they must never feed back into the glyph's measured size. The single
source of truth for glyph size/aspect is the decoration-free tight box
(`base_rect` = `tight.out_width × tight.out_height`), fit **uniformly**
(aspect-preserving) into Layout.

Corollary — **deliberate deformation is a separate, explicit channel.** Effects
that *intentionally* squash/stretch the font (压缩字体), or manual
scale/rotate/translate, act on the glyph's target geometry and go through
`ClipTransform` (today: similarity — uniform scale + rotate + translate) or a
future explicit non-uniform `scaleX/scaleY` channel. They must NOT be smuggled
in via decoration insets. This keeps the two concerns from polluting each other,
and in particular **forbids reintroducing host-side text measurement to rescale
`dst`** in response to a decoration change — the bug class this fix removed.
