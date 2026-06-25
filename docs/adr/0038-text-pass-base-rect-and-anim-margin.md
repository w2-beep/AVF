---
status: proposed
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
size) into the clip's Layout via `clip_model_matrix`. The animation margin, by
construction, sits outside Layout and is clipped only by the canvas — the same
freedom ADR-0034 already grants whole-clip transforms, extended to per-glyph
motion inside the Text Pass.**

- `anim_margin` is computed in **host-testable core** by
  `compute_anim_extents(TextAnim, TextLayout)` — scan each Property Curve's
  keyframe value range, derive per-glyph reach under scale (half-diagonal),
  rotation, and translate, and take the per-side max across glyphs. Same shape
  as `compute_ink_insets` / `resolve_text_style` (ADR-0037): core decides the
  box, the platform layer only draws.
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

- `ClipRenderItem.source` / `CachedFrame` (or the equivalent Text Pass output
  handle) gains a `base_rect_in_texture` field; `clip_model_matrix` is updated
  to fit `base_rect`, not the full texture. For non-text and static-text
  clips the base rect equals the full texture, so the new field is
  backwards-compatible (defaults collapse to today's behaviour and no existing
  call site changes meaning).
- `compute_anim_extents` joins the core "decide the box" cluster
  (`compute_ink_insets`, `resolve_text_style`), host-tested against curve
  keyframe value ranges. The platform Text Pass becomes a thin GL binder for
  the animated path too.
- Per-glyph 花字 acquires the same visual freedom the whole-clip Layout
  transform already has: motion is clipped by the canvas, not by Layout — so a
  letter can fly in from outside Layout and never abruptly disappear at its
  edge.
