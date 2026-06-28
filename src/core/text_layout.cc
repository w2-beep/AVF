// Text Pass CPU half (ADR-0036, issue 0034). Shape a line, ensure each glyph in
// the atlas, and box the glyph quads into a tight output texture. The MSDF is
// resolution-independent, so a glyph's atlas cell (rasterized at atlas.px_em())
// is scaled by display_px / px_em to its on-screen size.
#include "avf/core/text_layout.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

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

namespace {

// One glyph queued for a line, in line-local pen space (x grows right from the
// line origin); `gid` is the font glyph index. Spaces are gaps, not glyphs.
// `stagger_index` is this glyph's slot in the per-character counter the Text
// Pass uses to phase-shift TextAnim curves (issue 0038); travels with the glyph
// through line-wrap so the final TextQuad reports it in reading order.
struct LineGlyph {
    std::uint32_t gid = 0;
    float         x   = 0.0f;  // pen-space x of the glyph's shaping origin
    int           stagger_index = 0;
};

struct Line {
    std::vector<LineGlyph> glyphs;
    float                  width = 0.0f;  // pen advance width, no letter spacing
};

// Greedily pack the whitespace-separated words of one paragraph into lines,
// breaking when adding a word would exceed `wrap_px` (0 = never wrap). A word
// wider than the wrap width overflows on its own line rather than mid-word
// breaking (v1 Latin). `letter_px` (the per-gap letter spacing added later in
// layout_text_block) must enter the wrap decision too, or non-zero spacing
// silently overruns `wrap_px`: the placed line width is
// (advances) + (glyph_count - 1) * letter_px, so the break test uses the same.
void wrap_paragraph(const FontFace& face, std::string_view para, float display_px,
                    float space_adv, float letter_px, float wrap_px,
                    int& stagger_counter, std::vector<Line>& lines) {
    Line cur;
    auto flush = [&] {
        cur.width = std::max(cur.width, 0.0f);
        lines.push_back(std::move(cur));
        cur = Line{};
    };

    std::size_t i = 0;
    bool        had_word = false;
    while (i <= para.size()) {
        // Collect the next run of non-space characters as one word; each space
        // advances the stagger counter (issue 0038: a space takes one slot, so
        // "A B" gets stagger_index [0, 2]).
        while (i < para.size() && para[i] == ' ') {
            ++i;
            ++stagger_counter;
        }
        std::size_t start = i;
        while (i < para.size() && para[i] != ' ') ++i;
        if (start == i) break;  // trailing spaces only

        const std::string_view word = para.substr(start, i - start);
        const ShapedLine shaped = shape_run(face, word, display_px);
        const float      ww     = shaped.width;

        const float lead = cur.glyphs.empty() ? 0.0f : space_adv;
        // Letter spacing on the prospective line: one gap per successive glyph
        // (the current glyphs + this word's), matching the placed width below.
        const std::size_t glyphs_if_added =
            cur.glyphs.size() + shaped.glyphs.size();
        const float ls_if_added =
            glyphs_if_added > 0 ? (static_cast<float>(glyphs_if_added) - 1.0f) *
                                      std::max(letter_px, 0.0f)
                                : 0.0f;
        if (wrap_px > 0.0f && !cur.glyphs.empty() &&
            cur.width + lead + ww + ls_if_added > wrap_px) {
            flush();
        }

        const float base = cur.glyphs.empty() ? 0.0f : cur.width + space_adv;
        for (const ShapedGlyph& g : shaped.glyphs) {
            cur.glyphs.push_back({g.glyph_id, base + g.pen_x, stagger_counter++});
        }
        cur.width = base + ww;
        had_word  = true;
    }

    // Always emit the line for a non-empty paragraph (even if it produced no
    // visible glyphs); an empty paragraph still advances the baseline so blank
    // lines create vertical spacing.
    if (had_word || cur.glyphs.empty()) flush();
}

}  // namespace

TextLayout layout_text_block(const FontFace& face, GlyphAtlas& atlas,
                             std::string_view utf8, float display_px,
                             const TextBlockOpts& opts) {
    TextLayout out;
    if (display_px <= 0.0f || atlas.px_em() <= 0) return out;

    const float       scale     = display_px / static_cast<float>(atlas.px_em());
    const float       letter_px = opts.letter_spacing_em * display_px;
    const FontMetrics fm        = font_metrics(face, display_px);
    const float space_adv       = shape_run(face, " ", display_px).width;

    // Split into paragraphs on '\n', wrapping each into lines. One stagger
    // counter spans the whole block so TextAnim's per-character phase is
    // continuous across lines (issue 0038); '\n' does not advance it.
    std::vector<Line> lines;
    std::size_t       p = 0;
    int               stagger_counter = 0;
    while (p <= utf8.size()) {
        std::size_t nl = utf8.find('\n', p);
        const std::string_view para =
            utf8.substr(p, nl == std::string_view::npos ? std::string_view::npos
                                                        : nl - p);
        wrap_paragraph(face, para, display_px, space_adv, letter_px,
                       opts.wrap_width_px, stagger_counter, lines);
        if (nl == std::string_view::npos) break;
        p = nl + 1;
    }

    // Apply letter spacing within each line (between successive glyphs) and find
    // the alignment reference width.
    float content_w = opts.wrap_width_px;
    for (Line& ln : lines) {
        if (!ln.glyphs.empty()) {
            for (std::size_t k = 0; k < ln.glyphs.size(); ++k) {
                ln.glyphs[k].x += static_cast<float>(k) * letter_px;
            }
            ln.width += static_cast<float>(ln.glyphs.size() - 1) * letter_px;
        }
        content_w = std::max(content_w, ln.width);
    }

    // Place every glyph in a common block coordinate space (baseline-anchored,
    // y-down), tracking the ink bounds. `stagger_index` rides through from the
    // shaping pass into the final TextQuad (issue 0038).
    struct Placed {
        const GlyphAtlasEntry* e;
        float                  x, y, w, h;
        int                    stagger_index;
    };
    std::vector<Placed> placed;
    float min_x = std::numeric_limits<float>::infinity();
    float min_y = std::numeric_limits<float>::infinity();
    float max_x = -std::numeric_limits<float>::infinity();
    float max_y = -std::numeric_limits<float>::infinity();

    const float line_adv = fm.line_height * opts.line_spacing;
    float       baseline = fm.ascent;
    for (const Line& ln : lines) {
        float off_x = 0.0f;
        if (opts.align == TextAlign::Center) off_x = (content_w - ln.width) * 0.5f;
        else if (opts.align == TextAlign::Right) off_x = content_w - ln.width;

        for (const LineGlyph& lg : ln.glyphs) {
            const GlyphAtlasEntry* e = atlas.ensure(lg.gid);
            if (e == nullptr) continue;  // no outline (e.g. a space)
            const float w = e->w * scale;
            const float h = e->h * scale;
            const float x = off_x + lg.x + e->left * scale;
            const float y = baseline + e->top * scale;  // top above baseline (neg)
            placed.push_back({e, x, y, w, h, lg.stagger_index});
            min_x = std::min(min_x, x);
            min_y = std::min(min_y, y);
            max_x = std::max(max_x, x + w);
            max_y = std::max(max_y, y + h);
            out.px_range = e->px_range * scale;
        }
        baseline += line_adv;
    }

    if (placed.empty()) return out;

    out.out_width  = static_cast<int>(std::ceil(max_x - min_x));
    out.out_height = static_cast<int>(std::ceil(max_y - min_y));
    out.quads.reserve(placed.size());
    for (const Placed& pl : placed) {
        TextQuad q;
        q.dst_x   = pl.x - min_x;
        q.dst_y   = pl.y - min_y;
        q.dst_w   = pl.w;
        q.dst_h   = pl.h;
        q.atlas_x = pl.e->x;
        q.atlas_y = pl.e->y;
        q.atlas_w = pl.e->w;
        q.atlas_h = pl.e->h;
        q.stagger_index = pl.stagger_index;
        out.quads.push_back(q);
    }
    return out;
}

InkInsets compute_ink_insets(const TextStyleExtents& s) {
    const float o = std::max(s.outline_px, 0.0f);
    InkInsets ins{o, o, o, o};  // outline reaches o on every side

    if (s.shadow_on) {
        const float soft = std::max(s.shadow_soft_px, 0.0f);
        // The shadow is the outlined silhouette shifted by (dx,dy) and softened.
        ins.right  = std::max(ins.right,  std::max(s.shadow_dx_px, 0.0f) + soft + o);
        ins.left   = std::max(ins.left,  std::max(-s.shadow_dx_px, 0.0f) + soft + o);
        ins.bottom = std::max(ins.bottom, std::max(s.shadow_dy_px, 0.0f) + soft + o);
        ins.top    = std::max(ins.top,   std::max(-s.shadow_dy_px, 0.0f) + soft + o);
    }
    if (s.background_on) {
        const float p = std::max(s.background_pad_px, 0.0f);
        ins.left   = std::max(ins.left, p);
        ins.top    = std::max(ins.top, p);
        ins.right  = std::max(ins.right, p);
        ins.bottom = std::max(ins.bottom, p);
    }
    if (s.glow_on) {
        // The bloom surrounds the outlined silhouette, so it reaches
        // outline + radius on every side (ADR-0039).
        const float g = std::max(s.glow_px, 0.0f) + o;
        ins.left   = std::max(ins.left, g);
        ins.top    = std::max(ins.top, g);
        ins.right  = std::max(ins.right, g);
        ins.bottom = std::max(ins.bottom, g);
    }
    return ins;
}

ResolvedTextStyle resolve_text_style(const TextStyleEm& style, float em,
                                     float px_range, int tight_w, int tight_h) {
    ResolvedTextStyle r;
    const float range = px_range > 0.0f ? px_range : 1.0f;

    const float outline_px = style.outline_width > 0.0f ? style.outline_width * em
                                                        : 0.0f;
    const float shadow_dx_px = style.shadow_dx * em;
    const float shadow_dy_px = style.shadow_dy * em;
    const float shadow_soft_px = style.shadow_softness * em;
    const float bg_pad_px = std::max(style.background_pad * em, 0.0f);
    const float glow_px = style.glow_on ? std::max(style.glow_radius * em, 0.0f)
                                        : 0.0f;

    TextStyleExtents ext;
    ext.outline_px        = outline_px;
    ext.shadow_on         = style.shadow_on;
    ext.shadow_dx_px      = shadow_dx_px;
    ext.shadow_dy_px      = shadow_dy_px;
    ext.shadow_soft_px    = shadow_soft_px;
    ext.background_on     = style.background_on;
    ext.background_pad_px = bg_pad_px;
    ext.glow_on           = style.glow_on;
    ext.glow_px           = glow_px;
    r.insets = compute_ink_insets(ext);

    r.out_width  = tight_w + static_cast<int>(std::ceil(r.insets.left + r.insets.right));
    r.out_height = tight_h + static_cast<int>(std::ceil(r.insets.top + r.insets.bottom));

    // Clamp the outline to the spread edge so it can never flood the cell into a
    // solid box (ADR-0037). Shadow softness only widens the AA band, so it needs
    // no cap.
    r.outline_t    = std::clamp(outline_px / range, 0.0f, kMaxOutlineT);
    r.soft_norm    = std::max(shadow_soft_px / range, 0.0f);
    r.shadow_dx_px = shadow_dx_px;
    r.shadow_dy_px = shadow_dy_px;
    r.glow_on      = style.glow_on;
    r.glow_px      = glow_px;

    r.background_on = style.background_on;
    if (style.background_on) {
        const float bw = static_cast<float>(tight_w) + 2.0f * bg_pad_px;
        const float bh = static_cast<float>(tight_h) + 2.0f * bg_pad_px;
        r.background.x = r.insets.left - bg_pad_px;
        r.background.y = r.insets.top - bg_pad_px;
        r.background.w = bw;
        r.background.h = bh;
        r.background.radius =
            std::min(std::max(style.background_radius * em, 0.0f),
                     std::min(bw, bh) * 0.5f);
    }
    return r;
}

TextLayout expand_to_ink_bounds(const TextLayout& tight, const InkInsets& ins) {
    TextLayout out = tight;
    if (tight.out_width <= 0 || tight.out_height <= 0) return out;
    out.out_width  = tight.out_width +
                     static_cast<int>(std::ceil(ins.left + ins.right));
    out.out_height = tight.out_height +
                     static_cast<int>(std::ceil(ins.top + ins.bottom));
    for (TextQuad& q : out.quads) {
        q.dst_x += ins.left;
        q.dst_y += ins.top;
    }
    return out;
}

TextBoxPx measure_text_block(const FontFace& face, GlyphAtlas& atlas,
                             std::string_view utf8, float display_px,
                             const TextBlockOpts& opts,
                             const TextStyleEm& style) {
    if (utf8.empty() || display_px <= 0.0f) return {};
    const TextLayout tight = layout_text_block(face, atlas, utf8, display_px, opts);
    if (tight.quads.empty() || tight.out_width <= 0 || tight.out_height <= 0) {
        return {};
    }
    // Mirror TextPass::render's STATIC path: the output texture is the tight
    // block grown to ink bounds (resolve_text_style.out_*); no TextAnim margin.
    const ResolvedTextStyle rs = resolve_text_style(
        style, display_px, tight.px_range, tight.out_width, tight.out_height);
    return {rs.out_width, rs.out_height};
}

}  // namespace avf
