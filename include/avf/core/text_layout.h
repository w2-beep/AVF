// Text Pass CPU half (ADR-0036, issue 0034; CONTEXT "Text Pass"). Lays a shaped
// line of text out against a Glyph Atlas into per-glyph quads: where each glyph
// draws in the Text Pass OUTPUT texture and which atlas texels it samples. Pure
// core, host-testable; the platform Text Pass uploads the atlas once and draws
// these quads with an MSDF shader into one output texture, which then flows
// through the ordinary Layout/opacity/composite path.
//
// Scope: single font, LTR. `layout_text_block` handles multi-line text (explicit
// '\n' + greedy word wrap), horizontal alignment, and letter/line spacing (issue
// 0036); `layout_text_line` is the original single-line primitive it builds on.
// Per-glyph animation is still a later slice.
#pragma once

#include <string_view>
#include <vector>

#include "avf/core/glyph_atlas.h"
#include "avf/core/text_shape.h"

namespace avf {

// One glyph's placement: a destination rect in the output texture (px, top-left
// origin, y-down) and the source rect in the atlas texture (texels, same
// convention). The MSDF shader samples the atlas rect and writes the dst rect.
// `stagger_index` (issue 0038) is the glyph's slot in the per-character stagger
// counter the Text Pass uses to phase-shift TextAnim curves: counts every
// visible glyph AND every space (cross-line, continuous; '\n' does not
// advance). Defaults to 0 so static layouts that never look at it behave the
// same as before.
struct TextQuad {
    float dst_x = 0.0f, dst_y = 0.0f, dst_w = 0.0f, dst_h = 0.0f;
    int   atlas_x = 0, atlas_y = 0, atlas_w = 0, atlas_h = 0;
    int   stagger_index = 0;
};

// The Text Pass output texture size plus the quads that fill it. `px_range` is
// the MSDF spread expressed in OUTPUT px (display-scaled), for the shader's
// screen-space edge reconstruction.
struct TextLayout {
    int                   out_width  = 0;
    int                   out_height = 0;
    std::vector<TextQuad> quads;
    float                 px_range = 0.0f;
};

// Shape `utf8` at `display_px` (px-per-em), ensure each glyph in `atlas`, and
// lay the glyphs out into a tightly-boxed output texture. Glyphs with no outline
// (e.g. spaces) advance the pen but emit no quad. Returns an empty layout for
// empty/whitespace-only input or a non-positive size.
TextLayout layout_text_line(const FontFace& face, GlyphAtlas& atlas,
                            std::string_view utf8, float display_px);

// Horizontal alignment of lines within a text block.
enum class TextAlign { Left, Center, Right };

// Block layout options (issue 0036). Magnitudes are em-relative so they stay
// resolution-independent like TextSpec.size: `letter_spacing_em` is a fraction
// of the em added between glyphs; `line_spacing` is a multiplier of the natural
// line height (1.0 = single-spaced); `wrap_width_px` is the line box width in
// OUTPUT px (0 = no wrapping, break only on explicit '\n'). Style-pixel concerns
// (outline/shadow/background padding) are NOT here — the Text Pass expands the
// tight block to ink bounds (ADR-0037).
struct TextBlockOpts {
    TextAlign align            = TextAlign::Left;
    float     letter_spacing_em = 0.0f;
    float     line_spacing     = 1.0f;
    float     wrap_width_px    = 0.0f;
};

// Lay multi-line text out into one tightly-boxed output texture: split on '\n',
// greedily word-wrap each paragraph at `opts.wrap_width_px` (whitespace breaks,
// Latin; a word wider than the wrap width overflows rather than mid-word break),
// align each line, and stack lines by the natural line height times
// `opts.line_spacing`. Quads are emitted in reading order (line by line, glyph by
// glyph). Returns an empty layout for empty/whitespace-only input or a
// non-positive size.
TextLayout layout_text_block(const FontFace& face, GlyphAtlas& atlas,
                             std::string_view utf8, float display_px,
                             const TextBlockOpts& opts);

// Per-side expansion (px) of a tight text block to its ink bounds: outline,
// shadow and background all draw OUTSIDE the tight glyph box, so the Text Pass
// output texture must be grown or they clip (ADR-0037).
struct InkInsets {
    float left = 0.0f, top = 0.0f, right = 0.0f, bottom = 0.0f;
};

// Style extents in OUTPUT px from which to derive ink insets. `outline_px`
// widens the silhouette on every side; the soft shadow extends in its offset
// direction by |offset| + softness (on top of the outline it copies); the
// background pads every side. All already display-scaled.
struct TextStyleExtents {
    float outline_px      = 0.0f;
    bool  shadow_on       = false;
    float shadow_dx_px    = 0.0f;
    float shadow_dy_px    = 0.0f;
    float shadow_soft_px  = 0.0f;
    bool  background_on   = false;
    float background_pad_px = 0.0f;
    // 外发光 (ADR-0039): a symmetric bloom around the outlined silhouette, so it
    // reaches outline_px + glow_px on EVERY side. Folded into the ink term (it is
    // part of the styled text, not animation overdraw).
    bool  glow_on         = false;
    float glow_px         = 0.0f;  // blur radius beyond the outline, output px
};

// Derive the per-side ink insets from style extents: each side takes the MAX of
// the outline reach, the shadow reach in that direction, and the background pad.
InkInsets compute_ink_insets(const TextStyleExtents& s);

// Return a copy of `tight` with every quad shifted by (ins.left, ins.top) and
// the output box grown by the insets on each side (atlas refs unchanged). Used
// by the Text Pass to reserve room for outline/shadow/background.
TextLayout expand_to_ink_bounds(const TextLayout& tight, const InkInsets& ins);

// Em-relative styling magnitudes (a fraction of the type size), the core-side
// mirror of the api TextSpec's style fields. Kept api-free so resolution lives
// in host-testable core (ADR-0037); the Text Pass maps TextSpec → this.
struct TextStyleEm {
    float outline_width    = 0.0f;  // em; 0 = no outline
    bool  shadow_on        = false;
    float shadow_dx        = 0.0f;  // em (right)
    float shadow_dy        = 0.0f;  // em (down)
    float shadow_softness  = 0.0f;  // em
    bool  background_on    = false;
    float background_pad    = 0.0f;  // em
    float background_radius = 0.0f;  // em
    bool  glow_on          = false;
    float glow_radius      = 0.0f;  // em; bloom reach beyond the outline (ADR-0039)
};

// A rounded rectangle in the EXPANDED output-texture px space (top-left origin).
struct StyleRect {
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f, radius = 0.0f;
};

// Everything the GL Text Pass needs to draw the styled layers, all derived from
// em-relative style + scale: the ink insets, the expanded texture size, the
// outline / shadow band thresholds in MSDF (median) units, the shadow offset in
// px, and the background rect. The single home for every em→px→median derivation
// (ADR-0037), so the Text Pass is a thin GL binder and the math is host-tested.
struct ResolvedTextStyle {
    InkInsets insets;
    int       out_width  = 0;
    int       out_height = 0;
    float     outline_t  = 0.0f;  // median units, clamped to [0, kMaxOutlineT]
    float     soft_norm  = 0.0f;  // median units (shadow edge softness)
    float     shadow_dx_px = 0.0f;
    float     shadow_dy_px = 0.0f;
    bool      background_on = false;
    StyleRect background;
    bool      glow_on    = false;
    float     glow_px    = 0.0f;  // bloom radius beyond the outline, output px (ADR-0039)
};

// The largest representable outward outline in MSDF median units: the distance
// field only extends to the spread edge (median 0 => -0.5 from the 0.5 edge), so
// an outline_t beyond this would flood the whole atlas cell into a solid box.
// At px_range = 2*pad and px_em=48 this maps to outline_width ≈ 0.125 em.
inline constexpr float kMaxOutlineT = 0.5f;

// Resolve em-relative style against the display scale into ready-to-bind GL
// values. `em` is the type size in output px, `px_range` the MSDF spread in
// output px (TextLayout::px_range), and `tight_w/h` the un-expanded block size.
ResolvedTextStyle resolve_text_style(const TextStyleEm& style, float em,
                                     float px_range, int tight_w, int tight_h);

// The ink-expanded Text Pass OUTPUT texture size in px (ADR-0003 demo Phase 2).
// Identical to what TextPass::render produces for STATIC text (no TextAnim):
// lay the block out tight, then resolve the style and grow to ink bounds. This
// is the source rectangle the Compositor aspect-fits into a Text Clip's dst_rect
// (clip_model_matrix's src_w×src_h), so the host needs it to size the canvas
// selection box to hug the rendered text exactly. Returns {0,0} for empty /
// whitespace-only input or a non-positive size. Pure core, host-testable.
struct TextBoxPx {
    int width  = 0;
    int height = 0;
};
TextBoxPx measure_text_block(const FontFace& face, GlyphAtlas& atlas,
                             std::string_view utf8, float display_px,
                             const TextBlockOpts& opts,
                             const TextStyleEm& style);

}  // namespace avf
