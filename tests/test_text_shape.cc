// Host tests for core text shaping/layout (ADR-0036, issue 0034).
//
// Behavioural assertions only — no font-version-specific metric values — so the
// tests survive a font swap: glyph COUNT, monotonic pen advance, and
// width == sum-of-advances are properties of correct shaping, not of Roboto.
#include "avf/core/text_shape.h"

#include "avf/core/glyph_msdf.h"

#include <algorithm>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <vector>

#include <gtest/gtest.h>

namespace {

std::vector<unsigned char> read_file(const char* path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f),
            std::istreambuf_iterator<char>()};
}

avf::FontFace load_test_face() {
    auto bytes = read_file(AVF_TEST_FONT_PATH);
    EXPECT_FALSE(bytes.empty()) << "test font missing: " << AVF_TEST_FONT_PATH;
    auto face = avf::FontFace::from_bytes(std::move(bytes));
    EXPECT_TRUE(face.has_value());
    return std::move(*face);
}

}  // namespace

TEST(TextShape, ShapesAsciiRunIntoMonotonicPositionedGlyphs) {
    avf::FontFace face = load_test_face();

    avf::ShapedLine line = avf::shape_run(face, "abc", 48.0f);

    // One glyph per ASCII letter.
    ASSERT_EQ(line.glyphs.size(), 3u);

    // The pen starts at the origin and advances strictly left-to-right.
    EXPECT_FLOAT_EQ(line.glyphs.front().pen_x, 0.0f);
    for (std::size_t i = 1; i < line.glyphs.size(); ++i) {
        EXPECT_GT(line.glyphs[i].pen_x, line.glyphs[i - 1].pen_x);
    }

    // Every glyph carries a positive advance, and the line width is their sum.
    float sum = 0.0f;
    for (const auto& g : line.glyphs) {
        EXPECT_GT(g.advance, 0.0f);
        sum += g.advance;
    }
    EXPECT_FLOAT_EQ(line.width, sum);
}

TEST(TextShape, AdvanceScalesWithPixelSize) {
    avf::FontFace face = load_test_face();

    avf::ShapedLine small = avf::shape_run(face, "abc", 24.0f);
    avf::ShapedLine big   = avf::shape_run(face, "abc", 48.0f);

    ASSERT_EQ(small.glyphs.size(), big.glyphs.size());
    ASSERT_GT(small.width, 0.0f);

    // Doubling pixels-per-em doubles the line width — guards the px*64 / /64
    // fixed-point scale mapping we author in shape_run (1/64-px rounding only).
    EXPECT_NEAR(big.width, small.width * 2.0f, small.width * 0.02f);
}

namespace {
float median3(float a, float b, float c) {
    return std::max(std::min(a, b), std::min(std::max(a, b), c));
}
}  // namespace

TEST(GlyphMsdf, GeneratesFieldWithGlyphInsideAndPaddingOutside) {
    avf::FontFace face = load_test_face();

    // Resolve a real glyph id for 'A' via shaping.
    avf::ShapedLine line = avf::shape_run(face, "A", 64.0f);
    ASSERT_EQ(line.glyphs.size(), 1u);
    const std::uint32_t gid = line.glyphs.front().glyph_id;

    const int pad = 4;
    auto m = avf::generate_glyph_msdf(face, gid, /*px_em=*/48, pad);
    ASSERT_TRUE(m.has_value());

    EXPECT_GT(m->width, 0);
    EXPECT_GT(m->height, 0);
    ASSERT_EQ(m->rgb.size(),
              static_cast<std::size_t>(m->width) * m->height * 3);

    // The padding corner is OUTSIDE the glyph: reconstructed distance < 0.5.
    EXPECT_LT(median3(m->rgb[0], m->rgb[1], m->rgb[2]), 0.5f);

    // Somewhere INSIDE the glyph the reconstructed distance exceeds 0.5 — i.e.
    // a real signed field with both interior and exterior, not a flat buffer.
    bool any_inside = false;
    for (std::size_t i = 0; i + 2 < m->rgb.size(); i += 3) {
        if (median3(m->rgb[i], m->rgb[i + 1], m->rgb[i + 2]) > 0.5f) {
            any_inside = true;
            break;
        }
    }
    EXPECT_TRUE(any_inside);
}
