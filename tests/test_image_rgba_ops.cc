#include "avf/core/image_rgba_ops.h"

#include <gtest/gtest.h>

#include <vector>

using avf::halve_rgba8_box;
using avf::premultiply_rgba8_inplace;

TEST(ImageRgbaOps, PremultiplyLeavesOpaqueTexelsUntouched) {
    std::vector<unsigned char> px = {10, 20, 30, 255};
    premultiply_rgba8_inplace(px.data(), 1, 1);
    EXPECT_EQ(px[0], 10);
    EXPECT_EQ(px[1], 20);
    EXPECT_EQ(px[2], 30);
    EXPECT_EQ(px[3], 255);
}

TEST(ImageRgbaOps, PremultiplyZeroAlphaZeroesRgb) {
    std::vector<unsigned char> px = {200, 100, 50, 0};
    premultiply_rgba8_inplace(px.data(), 1, 1);
    EXPECT_EQ(px[0], 0);
    EXPECT_EQ(px[1], 0);
    EXPECT_EQ(px[2], 0);
    EXPECT_EQ(px[3], 0);
}

TEST(ImageRgbaOps, PremultiplyHalfAlphaRoundsToNearest) {
    // a = 128: 255*128/255 = 128; with +127 round → (255*128+127)/255 = 128.
    std::vector<unsigned char> px = {255, 0, 128, 128};
    premultiply_rgba8_inplace(px.data(), 1, 1);
    EXPECT_EQ(px[0], 128);
    EXPECT_EQ(px[1], 0);
    EXPECT_EQ(px[2], 64);
    EXPECT_EQ(px[3], 128);
}

TEST(ImageRgbaOps, PremultiplyGuardsInvalidInput) {
    premultiply_rgba8_inplace(nullptr, 4, 4);  // must not crash
    std::vector<unsigned char> px = {1, 2, 3, 4};
    premultiply_rgba8_inplace(px.data(), 0, 4);
    EXPECT_EQ(px[0], 1);  // untouched
}

TEST(ImageRgbaOps, HalveTwoByTwoAveragesToOneTexel) {
    // Four texels, red channel 0/100/200/44 → (0+100+200+44+2)/4 = 86.
    std::vector<unsigned char> src = {
        0,   0, 0, 255,   100, 0, 0, 255,
        200, 0, 0, 255,   44,  0, 0, 255};
    int ow = 0, oh = 0;
    auto dst = halve_rgba8_box(src.data(), 2, 2, ow, oh);
    EXPECT_EQ(ow, 1);
    EXPECT_EQ(oh, 1);
    ASSERT_EQ(dst.size(), 4u);
    EXPECT_EQ(dst[0], 86);
    EXPECT_EQ(dst[3], 255);
}

TEST(ImageRgbaOps, HalveClampsOddDimensions) {
    // 3x3 halves to 1x1 (max(1, 3/2)); must read only in-bounds (clamp).
    std::vector<unsigned char> src(3 * 3 * 4, 40);
    int ow = 0, oh = 0;
    auto dst = halve_rgba8_box(src.data(), 3, 3, ow, oh);
    EXPECT_EQ(ow, 1);
    EXPECT_EQ(oh, 1);
    ASSERT_EQ(dst.size(), 4u);
    EXPECT_EQ(dst[0], 40);  // all equal → average equal
}

TEST(ImageRgbaOps, HalveFourByFourHalvesEachDim) {
    std::vector<unsigned char> src(4 * 4 * 4, 12);
    int ow = 0, oh = 0;
    auto dst = halve_rgba8_box(src.data(), 4, 4, ow, oh);
    EXPECT_EQ(ow, 2);
    EXPECT_EQ(oh, 2);
    EXPECT_EQ(dst.size(), static_cast<size_t>(2 * 2 * 4));
    for (unsigned char v : dst) EXPECT_EQ(v, 12);
}

TEST(ImageRgbaOps, HalveGuardsInvalidInput) {
    int ow = -1, oh = -1;
    auto dst = halve_rgba8_box(nullptr, 4, 4, ow, oh);
    EXPECT_TRUE(dst.empty());
    EXPECT_EQ(ow, 0);
    EXPECT_EQ(oh, 0);
}
