#include "avf/core/glyph_atlas.h"

#include "avf/core/text_shape.h"

#include <algorithm>
#include <cstddef>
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

float median3(float a, float b, float c) {
    return std::max(std::min(a, b), std::min(std::max(a, b), c));
}

bool overlaps(const avf::GlyphAtlasEntry& a, const avf::GlyphAtlasEntry& b) {
    return !(a.x + a.w <= b.x || b.x + b.w <= a.x || a.y + a.h <= b.y ||
             b.y + b.h <= a.y);
}

}  // namespace

TEST(GlyphAtlas, PacksDistinctGlyphsIntoNonOverlappingTexelRects) {
    avf::FontFace face = load_test_face();

    avf::ShapedLine line = avf::shape_run(face, "AV", 64.0f);
    ASSERT_EQ(line.glyphs.size(), 2u);
    const std::uint32_t id_a = line.glyphs[0].glyph_id;
    const std::uint32_t id_v = line.glyphs[1].glyph_id;
    ASSERT_NE(id_a, id_v);

    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    const avf::GlyphAtlasEntry* ea = atlas.ensure(id_a);
    const avf::GlyphAtlasEntry* ev = atlas.ensure(id_v);
    ASSERT_NE(ea, nullptr);
    ASSERT_NE(ev, nullptr);

    // Both rects sit inside the atlas texture and do not overlap.
    EXPECT_GT(ea->w, 0);
    EXPECT_GT(ea->h, 0);
    EXPECT_LE(ea->x + ea->w, atlas.width());
    EXPECT_LE(ea->y + ea->h, atlas.height());
    EXPECT_LE(ev->x + ev->w, atlas.width());
    EXPECT_LE(ev->y + ev->h, atlas.height());
    EXPECT_FALSE(overlaps(*ea, *ev));

    EXPECT_EQ(atlas.glyph_count(), 2u);

    // The 'A' really got blitted: somewhere inside its rect the reconstructed
    // distance exceeds 0.5 (glyph interior present in the atlas texture).
    const std::vector<float>& tex = atlas.rgb();
    const int                  w = atlas.width();
    bool any_inside = false;
    for (int y = ea->y; y < ea->y + ea->h && !any_inside; ++y) {
        for (int x = ea->x; x < ea->x + ea->w; ++x) {
            const std::size_t o = (static_cast<std::size_t>(y) * w + x) * 3;
            if (median3(tex[o], tex[o + 1], tex[o + 2]) > 0.5f) {
                any_inside = true;
                break;
            }
        }
    }
    EXPECT_TRUE(any_inside);
}

TEST(GlyphAtlas, EnsureIsIdempotentAndDoesNotRegrow) {
    avf::FontFace face = load_test_face();

    avf::ShapedLine line = avf::shape_run(face, "A", 64.0f);
    ASSERT_EQ(line.glyphs.size(), 1u);
    const std::uint32_t id_a = line.glyphs[0].glyph_id;

    avf::GlyphAtlas atlas(face, /*px_em=*/48, /*pad=*/4);

    const avf::GlyphAtlasEntry* first = atlas.ensure(id_a);
    ASSERT_NE(first, nullptr);
    const avf::GlyphAtlasEntry copy = *first;
    const std::size_t          h0   = static_cast<std::size_t>(atlas.height());

    // Second lookup returns the same placement and grows nothing.
    const avf::GlyphAtlasEntry* second = atlas.ensure(id_a);
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(second->x, copy.x);
    EXPECT_EQ(second->y, copy.y);
    EXPECT_EQ(second->w, copy.w);
    EXPECT_EQ(second->h, copy.h);
    EXPECT_EQ(atlas.glyph_count(), 1u);
    EXPECT_EQ(static_cast<std::size_t>(atlas.height()), h0);
}
