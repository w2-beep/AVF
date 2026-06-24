// CJK coverage for the engine-side text stack (ADR-0036, issue 0034) — the core
// of 剪映级花字. Exercises HarfBuzz CJK shaping, FreeType outline → MSDF, and
// atlas/layout on real Han characters, using a tiny subset of Noto Sans SC
// (the Latin Roboto fixture has no CJK glyphs and would shape to .notdef tofu).
#include "avf/core/glyph_atlas.h"
#include "avf/core/glyph_msdf.h"
#include "avf/core/text_layout.h"
#include "avf/core/text_shape.h"

#include <algorithm>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <vector>

#include <gtest/gtest.h>

namespace {

avf::FontFace load_face(const char* path) {
    std::ifstream in(path, std::ios::binary);
    std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(in)),
                                     std::istreambuf_iterator<char>());
    auto face = avf::FontFace::from_bytes(std::move(bytes));
    EXPECT_TRUE(face.has_value()) << "failed to load font: " << path;
    return std::move(*face);
}

avf::FontFace load_cjk_face() { return load_face(AVF_CJK_TEST_FONT_PATH); }

float median3(float a, float b, float c) {
    return std::max(std::min(a, b), std::min(std::max(a, b), c));
}

}  // namespace

TEST(TextCjk, ShapesHanToRealGlyphsNotNotdef) {
    avf::FontFace face = load_cjk_face();

    avf::ShapedLine line = avf::shape_run(face, "汉字", 64.0f);
    ASSERT_EQ(line.glyphs.size(), 2u);

    // Real CJK glyphs, not .notdef (glyph id 0 = tofu).
    EXPECT_NE(line.glyphs[0].glyph_id, 0u);
    EXPECT_NE(line.glyphs[1].glyph_id, 0u);
    EXPECT_NE(line.glyphs[0].glyph_id, line.glyphs[1].glyph_id);

    // Left-to-right advance with positive widths (CJK is full-width).
    EXPECT_GT(line.glyphs[0].advance, 0.0f);
    EXPECT_LT(line.glyphs[0].pen_x, line.glyphs[1].pen_x);
    EXPECT_GT(line.width, 0.0f);
}

TEST(TextCjk, LatinFontCannotRenderHan) {
    // Contrast / motivation for the (future) font-fallback cascade: the Latin
    // fixture maps a Han codepoint to .notdef.
    avf::FontFace latin = load_face(AVF_TEST_FONT_PATH);
    avf::ShapedLine line = avf::shape_run(latin, "汉", 64.0f);
    ASSERT_EQ(line.glyphs.size(), 1u);
    EXPECT_EQ(line.glyphs[0].glyph_id, 0u);  // tofu
}

TEST(TextCjk, GeneratesMsdfForAHanGlyph) {
    avf::FontFace face = load_cjk_face();

    avf::ShapedLine line = avf::shape_run(face, "字", 64.0f);
    ASSERT_EQ(line.glyphs.size(), 1u);
    const std::uint32_t gid = line.glyphs[0].glyph_id;

    const int pad = 4;
    auto m = avf::generate_glyph_msdf(face, gid, /*px_em=*/48, pad);
    ASSERT_TRUE(m.has_value());  // a Han glyph has many contours; must rasterize
    ASSERT_EQ(m->rgb.size(),
              static_cast<std::size_t>(m->width) * m->height * 3);

    // Padding corner is outside; somewhere inside the dense glyph is inside.
    EXPECT_LT(median3(m->rgb[0], m->rgb[1], m->rgb[2]), 0.5f);
    bool any_inside = false;
    for (std::size_t i = 0; i + 2 < m->rgb.size(); i += 3) {
        if (median3(m->rgb[i], m->rgb[i + 1], m->rgb[i + 2]) > 0.5f) {
            any_inside = true;
            break;
        }
    }
    EXPECT_TRUE(any_inside);
}

TEST(TextCjk, LaysOutAHanLineIntoQuads) {
    avf::FontFace   face = load_cjk_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    avf::TextLayout layout =
        avf::layout_text_line(face, atlas, "汉字", /*display_px=*/96.0f);

    ASSERT_EQ(layout.quads.size(), 2u);
    EXPECT_GT(layout.out_width, 0);
    EXPECT_GT(layout.out_height, 0);
    EXPECT_LT(layout.quads[0].dst_x, layout.quads[1].dst_x);
    for (const auto& q : layout.quads) {
        EXPECT_GT(q.atlas_w, 0);
        EXPECT_GT(q.atlas_h, 0);
    }
}
