// TextAnim — per-glyph animation for a Text Clip (ADR-0036 §9, ADR-0038, issue
// 0038; CONTEXT "TextAnim"). A nested value on a ClipDescriptor, parallel to
// TextSpec and orthogonal to the clip's whole-block Property Curves
// (ADR-0033/0034). Five Property-Curve channels animate per glyph inside the
// Text Pass (opacity, scale, translate_x / translate_y in em, rotation in
// degrees), each phase-shifted by `stagger_step * stagger_index` so a single
// curve becomes a 字一个个蹦出来 entrance.
//
// `compute_anim_frame` is the per-frame core path: take a TextAnim, the
// clip-relative time (ADR-0033 update for still clips), the em size in texture
// px, and the layout's quads (each carries its `stagger_index` from
// text_layout); return one `GlyphAnim` per quad — opacity scalar plus a 2×3
// affine in TEXTURE-PX SPACE (`pivot → scale → rotate → translate`, ADR-0034
// order, pivot at the glyph visual centre). The Text Pass GL layer binds these
// directly to the per-quad vertex transform and the alpha uniform — no math at
// the platform edge.
//
// Pure value type, host-testable. The match for the existing core "decide the
// box" cluster (compute_ink_insets, resolve_text_style, ADR-0037).
#pragma once

#include <vector>

#include "avf/core/clock_time.h"
#include "avf/core/property_curve.h"
#include "avf/core/text_layout.h"  // TextQuad

namespace avf {

// The per-glyph animation parameter pack on a Clip (CONTEXT TextAnim). Empty
// curves resolve to identity (1 for opacity/scale, 0 for translate/rotation);
// `stagger_step == 0` makes every glyph share the same local time, so all
// glyphs animate in lockstep inside the Text Pass (issue 0038 acceptance: zero
// stagger ⇒ all glyphs receive the same local time).
struct TextAnim {
    PropertyCurve opacity;       // [0,1] multiplier; empty ⇒ 1
    PropertyCurve scale;         // multiplier about glyph centre; empty ⇒ 1
    PropertyCurve translate_x;   // em fraction; right +; empty ⇒ 0
    PropertyCurve translate_y;   // em fraction; down +; empty ⇒ 0
    PropertyCurve rotation;      // degrees, clockwise +; empty ⇒ 0
    ClockTime     stagger_step{0};

    // True when every channel is empty — the whole TextAnim is a visual no-op,
    // so the Text Pass takes the ADR-0036 §8 static cache fast path. stagger
    // alone is deliberately NOT counted: with all curves empty every glyph
    // evaluates to identity regardless of its phase-shifted local time, so a
    // stagger-only TextAnim still animates nothing. The single source of truth
    // for "does this anim do anything?" (issue 0038) — the Text Pass gate and
    // any future caller ask the type, not re-derive the conjunction.
    [[nodiscard]] bool empty() const noexcept {
        return opacity.empty() && scale.empty() && translate_x.empty() &&
               translate_y.empty() && rotation.empty();
    }
};

// One glyph's animated state for the Text Pass: opacity scalar plus a 2×3
// affine in texture px space, applied as `[x'; y'] = M [x; y] + t` to the
// quad's vertices before NDC conversion. Identity by default so an empty
// TextAnim collapses to a no-op.
struct GlyphAnim {
    float opacity = 1.0f;
    float m00 = 1.0f, m01 = 0.0f, tx = 0.0f;
    float m10 = 0.0f, m11 = 1.0f, ty = 0.0f;
};

// One frame's worth of per-glyph animated state, indexed by `quads` order.
struct TextAnimFrame {
    std::vector<GlyphAnim> per_glyph;
};

// Resolve `anim` at `clip_relative_t` for each glyph in `quads`. `em_px` is the
// type size in texture px (the same `display_px` text_layout used to lay out
// the block) — needed to convert em-relative translate channels to texture px.
// `quads[i].stagger_index` drives the per-glyph phase. Empty curves and a
// zero/negative stagger_step are handled (lockstep, identity defaults).
[[nodiscard]] TextAnimFrame compute_anim_frame(const TextAnim& anim,
                                               ClockTime clip_relative_t,
                                               float em_px,
                                               const std::vector<TextQuad>& quads);

// Per-side anim margin in texture px — how far the worst-case animated glyph
// extends outside the tight (static) text box. Same shape as InkInsets
// (text_layout.h) but a separate type to keep the two reservations distinct
// (ADR-0038: ink and motion insets compose by ADDITION, not max). Empty
// TextAnim ⇒ all-zero margin, so the ADR-0036 §8 static cache fast path is
// unchanged.
struct AnimInsets {
    float left   = 0.0f;
    float top    = 0.0f;
    float right  = 0.0f;
    float bottom = 0.0f;
};

// Scan TextAnim's curve keyframe value ranges and compute the per-side margin
// needed so the worst-case animated glyph stays inside (base_rect + margin)
// (ADR-0038 / issue 0038). `em_px` converts the em-relative translate range to
// px; `tight_w/h` is the static box the margin is measured against (typically
// `TextLayout.out_width / out_height` after ink-expansion). Empty curves
// resolve to identity contributions, so a fully-empty TextAnim returns
// {0,0,0,0}.
// `glow_px` (ADR-0039) is the 外发光 blur radius beyond the outline (output px,
// == ResolvedTextStyle::glow_px) — the bloom's reach past the glyph silhouette,
// NOT counting the outline itself, which the glyph quad's atlas spread already
// carries. A per-glyph-animated glyph that flies out must keep its glow without
// clipping at the texture edge, so this is added to every side on top of the
// motion reach. 0 (the default) ⇒ no glow ⇒ today's margin, bit-for-bit.
[[nodiscard]] AnimInsets compute_anim_extents(const TextAnim& anim,
                                              float em_px,
                                              int tight_w, int tight_h,
                                              const std::vector<TextQuad>& quads,
                                              float glow_px = 0.0f);

}  // namespace avf
