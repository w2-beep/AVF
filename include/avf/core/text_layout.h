// Text Pass CPU half (ADR-0036, issue 0034; CONTEXT "Text Pass"). Lays a shaped
// line of text out against a Glyph Atlas into per-glyph quads: where each glyph
// draws in the Text Pass OUTPUT texture and which atlas texels it samples. Pure
// core, host-testable; the platform Text Pass uploads the atlas once and draws
// these quads with an MSDF shader into one output texture, which then flows
// through the ordinary Layout/opacity/composite path.
//
// v1: a single LTR line, single font. Multi-line / wrap / alignment / per-glyph
// animation arrive in later slices.
#pragma once

#include <string_view>
#include <vector>

#include "avf/core/glyph_atlas.h"
#include "avf/core/text_shape.h"

namespace avf {

// One glyph's placement: a destination rect in the output texture (px, top-left
// origin, y-down) and the source rect in the atlas texture (texels, same
// convention). The MSDF shader samples the atlas rect and writes the dst rect.
struct TextQuad {
    float dst_x = 0.0f, dst_y = 0.0f, dst_w = 0.0f, dst_h = 0.0f;
    int   atlas_x = 0, atlas_y = 0, atlas_w = 0, atlas_h = 0;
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

}  // namespace avf
