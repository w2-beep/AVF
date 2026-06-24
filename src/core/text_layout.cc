// Text Pass CPU half (ADR-0036, issue 0034). Shape a line, ensure each glyph in
// the atlas, and box the glyph quads into a tight output texture. The MSDF is
// resolution-independent, so a glyph's atlas cell (rasterized at atlas.px_em())
// is scaled by display_px / px_em to its on-screen size.
#include "avf/core/text_layout.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace avf {

TextLayout layout_text_line(const FontFace& face, GlyphAtlas& atlas,
                            std::string_view utf8, float display_px) {
    TextLayout out;
    if (display_px <= 0.0f || atlas.px_em() <= 0) return out;

    const float scale = display_px / static_cast<float>(atlas.px_em());
    const ShapedLine line = shape_run(face, utf8, display_px);

    // First pass: place each glyph box in pen space (baseline at y = 0, y-down,
    // so a glyph's top is negative) and track the overall bounds.
    struct Placed {
        const GlyphAtlasEntry* e;
        float                  x, y, w, h;  // pen-space box (top-left, y-down)
    };
    std::vector<Placed> placed;
    placed.reserve(line.glyphs.size());

    float min_x = std::numeric_limits<float>::infinity();
    float min_y = std::numeric_limits<float>::infinity();
    float max_x = -std::numeric_limits<float>::infinity();
    float max_y = -std::numeric_limits<float>::infinity();

    for (const ShapedGlyph& g : line.glyphs) {
        const GlyphAtlasEntry* e = atlas.ensure(g.glyph_id);
        if (e == nullptr) continue;  // no outline (e.g. a space): pen-only

        const float w = e->w * scale;
        const float h = e->h * scale;
        const float x = g.pen_x + e->left * scale;
        const float y = e->top * scale;  // top is above the baseline (negative)

        placed.push_back({e, x, y, w, h});
        min_x = std::min(min_x, x);
        min_y = std::min(min_y, y);
        max_x = std::max(max_x, x + w);
        max_y = std::max(max_y, y + h);
        out.px_range = e->px_range * scale;  // uniform across one font/size
    }

    if (placed.empty()) return out;

    out.out_width  = static_cast<int>(std::ceil(max_x - min_x));
    out.out_height = static_cast<int>(std::ceil(max_y - min_y));
    out.quads.reserve(placed.size());
    for (const Placed& p : placed) {
        TextQuad q;
        q.dst_x   = p.x - min_x;  // shift the box origin to (0,0)
        q.dst_y   = p.y - min_y;
        q.dst_w   = p.w;
        q.dst_h   = p.h;
        q.atlas_x = p.e->x;
        q.atlas_y = p.e->y;
        q.atlas_w = p.e->w;
        q.atlas_h = p.e->h;
        out.quads.push_back(q);
    }
    return out;
}

}  // namespace avf
