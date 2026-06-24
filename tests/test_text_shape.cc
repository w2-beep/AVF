// Host tests for core text shaping/layout (ADR-0036, issue 0034).
//
// Behavioural assertions only — no font-version-specific metric values — so the
// tests survive a font swap: glyph COUNT, monotonic pen advance, and
// width == sum-of-advances are properties of correct shaping, not of Roboto.
#include "avf/core/text_shape.h"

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
