#include "avf/core/text_fill.h"

#include <gtest/gtest.h>

namespace {

// Mirror of the shader's projection: where on the [0,1] ramp does a fragment at
// block position (x,y) px land? (No clamp here — the tests probe the raw mapping
// at the block corners, which are exactly 0 and 1.)
float t_at(const avf::GradientAxis& a, float x, float y) {
    return (x * a.dir_x + y * a.dir_y - a.origin) / a.length;
}

}  // namespace

TEST(GradientAxis, VerticalDownMapsTopToBottomAcrossHeight) {
    // 90° points straight down (+y in y-down space): "上→下" gradient. The top
    // edge of a 100×50 block is t=0, the bottom edge t=1, independent of x.
    const avf::GradientAxis a = avf::resolve_gradient_axis(90.0f, 100.0f, 50.0f);
    EXPECT_NEAR(t_at(a, 50.0f, 0.0f), 0.0f, 1e-4f);
    EXPECT_NEAR(t_at(a, 50.0f, 50.0f), 1.0f, 1e-4f);
}

TEST(GradientAxis, HorizontalMapsLeftToRightAcrossWidth) {
    // 0° points right (+x): "左→右" gradient. Left edge t=0, right edge t=1.
    const avf::GradientAxis a = avf::resolve_gradient_axis(0.0f, 100.0f, 50.0f);
    EXPECT_NEAR(t_at(a, 0.0f, 25.0f), 0.0f, 1e-4f);
    EXPECT_NEAR(t_at(a, 100.0f, 25.0f), 1.0f, 1e-4f);
}

TEST(GradientAxis, DiagonalAngleIsVisuallyTrueRegardlessOfAspect) {
    // The direction is pixel-space (cos,sin), so a 45° gradient runs at a true
    // visual 45° (dir_x == dir_y) even on a wide 200×100 block; the top-left
    // corner is t=0 and the bottom-right corner t=1.
    const avf::GradientAxis a = avf::resolve_gradient_axis(45.0f, 200.0f, 100.0f);
    EXPECT_NEAR(a.dir_x, a.dir_y, 1e-4f);
    EXPECT_NEAR(t_at(a, 0.0f, 0.0f), 0.0f, 1e-4f);
    EXPECT_NEAR(t_at(a, 200.0f, 100.0f), 1.0f, 1e-4f);
}

TEST(GradientAxis, ReversedAnglePutsZeroOnTheFarEdge) {
    // 180° points left (-x): the gradient reverses, so the RIGHT edge becomes
    // t=0 and the left edge t=1.
    const avf::GradientAxis a = avf::resolve_gradient_axis(180.0f, 100.0f, 50.0f);
    EXPECT_NEAR(t_at(a, 100.0f, 25.0f), 0.0f, 1e-4f);
    EXPECT_NEAR(t_at(a, 0.0f, 25.0f), 1.0f, 1e-4f);
}

TEST(GradientAxis, DegenerateBlockKeepsDivisionSafe) {
    // A zero-area block must not yield length 0 (the shader divides by it).
    const avf::GradientAxis a = avf::resolve_gradient_axis(90.0f, 0.0f, 0.0f);
    EXPECT_GT(a.length, 0.0f);
}

TEST(GradientFill, FewerThanTwoStopsIsInactive) {
    // 0 or 1 stop is a solid fill — the gradient is inactive, count 0.
    EXPECT_FALSE(avf::resolve_gradient_fill({}).active);
    const avf::GradientFill one =
        avf::resolve_gradient_fill({{0.5f, 0xFF0000FFu}});
    EXPECT_FALSE(one.active);
    EXPECT_EQ(one.count, 0);
}

TEST(GradientFill, SortsStopsAscendingRegardlessOfInputOrder) {
    // The shader's piecewise lerp needs ascending positions; resolve sorts, so a
    // reversed input yields the SAME ordered result as a sorted input. This is
    // the canonicalisation the cache key relies on (no key churn on reorder).
    const avf::GradientFill a = avf::resolve_gradient_fill(
        {{0.0f, 0xFF0000FFu}, {1.0f, 0x0000FFFFu}});
    const avf::GradientFill b = avf::resolve_gradient_fill(
        {{1.0f, 0x0000FFFFu}, {0.0f, 0xFF0000FFu}});
    ASSERT_EQ(a.count, 2);
    ASSERT_EQ(b.count, 2);
    EXPECT_FLOAT_EQ(b.position[0], 0.0f);
    EXPECT_FLOAT_EQ(b.position[1], 1.0f);
    // First stop is red, second blue, regardless of input order.
    EXPECT_FLOAT_EQ(b.color[0], 1.0f);   // r of stop 0
    EXPECT_FLOAT_EQ(b.color[6], 1.0f);   // b of stop 1
    for (int i = 0; i < 8; ++i) EXPECT_FLOAT_EQ(a.color[i], b.color[i]);
    EXPECT_FLOAT_EQ(a.position[0], b.position[0]);
    EXPECT_FLOAT_EQ(a.position[1], b.position[1]);
}

TEST(GradientFill, ClampsStopPositionsToUnitRange) {
    // Out-of-range positions must clamp so the shader's t lookup stays in [0,1].
    const avf::GradientFill f = avf::resolve_gradient_fill(
        {{-0.5f, 0xFF0000FFu}, {1.5f, 0x0000FFFFu}});
    ASSERT_EQ(f.count, 2);
    EXPECT_FLOAT_EQ(f.position[0], 0.0f);
    EXPECT_FLOAT_EQ(f.position[1], 1.0f);
}

TEST(GradientFill, UnpacksRgbaToStraightFloats) {
    // 0xRRGGBBAA -> straight float RGBA in [0,1].
    const avf::GradientFill f = avf::resolve_gradient_fill(
        {{0.0f, 0xFF8000FFu}, {1.0f, 0x000000FFu}});
    EXPECT_FLOAT_EQ(f.color[0], 1.0f);            // R = 0xFF
    EXPECT_NEAR(f.color[1], 0x80 / 255.0f, 1e-6f); // G = 0x80
    EXPECT_FLOAT_EQ(f.color[2], 0.0f);            // B = 0x00
    EXPECT_FLOAT_EQ(f.color[3], 1.0f);            // A = 0xFF
}

TEST(GradientFill, CapsStopCountToTheShaderMaximum) {
    // More than kMaxGradientStops stops are capped (the shader binds fixed arrays).
    std::vector<avf::GradientStopU32> many;
    for (int i = 0; i < 12; ++i)
        many.push_back({i / 11.0f, 0xFFFFFFFFu});
    const avf::GradientFill f = avf::resolve_gradient_fill(many);
    EXPECT_TRUE(f.active);
    EXPECT_EQ(f.count, avf::kMaxGradientStops);
}
