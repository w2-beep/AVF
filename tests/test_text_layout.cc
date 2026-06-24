#include "avf/core/text_layout.h"

#include "avf/core/glyph_atlas.h"
#include "avf/core/text_shape.h"

#include <fstream>
#include <iterator>
#include <vector>

#include <gtest/gtest.h>

namespace {

avf::FontFace load_test_face() {
    std::ifstream in(AVF_TEST_FONT_PATH, std::ios::binary);
    std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(in)),
                                     std::istreambuf_iterator<char>());
    auto face = avf::FontFace::from_bytes(std::move(bytes));
    EXPECT_TRUE(face.has_value());
    return std::move(*face);
}

}  // namespace

TEST(GlyphAtlas, PacksGuttersBetweenCellsToPreventBleed) {
    // The Text Pass samples the atlas bilinearly; if two glyph cells abut, an
    // edge sample of one glyph reads into the next and leaks coverage as a faint
    // vertical seam between glyphs (ADR-0036). Adjacent cells must be separated by
    // a transparent gutter: the first two glyphs land on the same shelf (y=0),
    // packed left to right, so the second's left edge must clear the first's right
    // edge, and the separating column must be fully transparent.
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/6);

    const avf::ShapedLine line = avf::shape_run(face, "AV", /*px=*/48.0f);
    ASSERT_GE(line.glyphs.size(), 2u);
    const avf::GlyphAtlasEntry* a = atlas.ensure(line.glyphs[0].glyph_id);
    const avf::GlyphAtlasEntry* b = atlas.ensure(line.glyphs[1].glyph_id);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_EQ(a->y, b->y);  // same shelf

    // A clear gap separates the two cells horizontally.
    EXPECT_GT(b->x, a->x + a->w);

    // Every separating column (a's right edge .. b's left edge) is all-zero across
    // a's row span — a transparent gutter, so a bilinear edge sample blends with
    // transparency rather than the neighbouring glyph.
    const std::vector<float>& rgb = atlas.rgb();
    const int W = atlas.width();
    for (int gx = a->x + a->w; gx < b->x; ++gx) {
        for (int gy = a->y; gy < a->y + a->h; ++gy) {
            const std::size_t o = (static_cast<std::size_t>(gy) * W + gx) * 3;
            EXPECT_EQ(rgb[o + 0], 0.0f);
            EXPECT_EQ(rgb[o + 1], 0.0f);
            EXPECT_EQ(rgb[o + 2], 0.0f);
        }
    }
}

TEST(TextLayout, LaysGlyphsLeftToRightInsideTheOutputBox) {
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    avf::TextLayout layout =
        avf::layout_text_line(face, atlas, "AV", /*display_px=*/96.0f);

    ASSERT_EQ(layout.quads.size(), 2u);
    EXPECT_GT(layout.out_width, 0);
    EXPECT_GT(layout.out_height, 0);
    EXPECT_GT(layout.px_range, 0.0f);

    for (const auto& q : layout.quads) {
        // Every quad sits inside the output texture box.
        EXPECT_GE(q.dst_x, 0.0f);
        EXPECT_GE(q.dst_y, 0.0f);
        EXPECT_LE(q.dst_x + q.dst_w, static_cast<float>(layout.out_width) + 0.5f);
        EXPECT_LE(q.dst_y + q.dst_h, static_cast<float>(layout.out_height) + 0.5f);
        // It references a real atlas cell.
        EXPECT_GT(q.atlas_w, 0);
        EXPECT_GT(q.atlas_h, 0);
    }

    // Left-to-right: the second glyph draws to the right of the first.
    EXPECT_LT(layout.quads[0].dst_x, layout.quads[1].dst_x);
}

TEST(TextLayout, DisplaySizeScalesQuadsRelativeToAtlasCells) {
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    // display_px is double the atlas px_em, so each quad is ~2x its atlas cell.
    avf::TextLayout layout =
        avf::layout_text_line(face, atlas, "A", /*display_px=*/96.0f);
    ASSERT_EQ(layout.quads.size(), 1u);

    const auto& q = layout.quads[0];
    EXPECT_NEAR(q.dst_w, q.atlas_w * 2.0f, q.atlas_w * 0.02f);
    EXPECT_NEAR(q.dst_h, q.atlas_h * 2.0f, q.atlas_h * 0.02f);
}

TEST(TextLayout, WhitespaceOnlyYieldsEmptyLayout) {
    avf::FontFace   face = load_test_face();
    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    avf::TextLayout layout =
        avf::layout_text_line(face, atlas, " ", /*display_px=*/96.0f);
    EXPECT_TRUE(layout.quads.empty());
    EXPECT_EQ(layout.out_width, 0);
    EXPECT_EQ(layout.out_height, 0);
}
