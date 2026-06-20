#include "avf/core/layout_rect.h"

#include <gtest/gtest.h>

using namespace avf;

TEST(ClampDstRect, FullScreenPassesThrough) {
    auto r = clamp_dst_rect(0.0f, 0.0f, 1.0f, 1.0f);
    EXPECT_TRUE(r.visible);
    EXPECT_FLOAT_EQ(r.x, 0.0f);
    EXPECT_FLOAT_EQ(r.w, 1.0f);
}

TEST(ClampDstRect, DegenerateExtentIsInvisible) {
    EXPECT_FALSE(clamp_dst_rect(0.0f, 0.0f, 0.0f, 0.5f).visible);
    EXPECT_FALSE(clamp_dst_rect(0.0f, 0.0f, 0.5f, -0.1f).visible);
}

TEST(ClampDstRect, NegativeOriginShrinksExtent) {
    auto r = clamp_dst_rect(-0.25f, 0.0f, 0.5f, 1.0f);
    EXPECT_TRUE(r.visible);
    EXPECT_FLOAT_EQ(r.x, 0.0f);
    EXPECT_FLOAT_EQ(r.w, 0.25f);  // 0.5 + (-0.25)
}

TEST(ClampDstRect, OverflowClampsWidth) {
    auto r = clamp_dst_rect(0.75f, 0.0f, 0.5f, 1.0f);
    EXPECT_TRUE(r.visible);
    EXPECT_FLOAT_EQ(r.w, 0.25f);  // 1.0 - 0.75
}

TEST(ClampDstRect, ClampedEntirelyAwayIsInvisible) {
    // origin beyond canvas, width collapses to <= 0
    EXPECT_FALSE(clamp_dst_rect(1.5f, 0.0f, 0.4f, 1.0f).visible);
}

TEST(DstRectIsFull, OnlyExactUnitRect) {
    EXPECT_TRUE(dst_rect_is_full(0.0f, 0.0f, 1.0f, 1.0f));
    EXPECT_FALSE(dst_rect_is_full(0.0f, 0.0f, 1.0f, 0.5f));
    EXPECT_FALSE(dst_rect_is_full(0.1f, 0.0f, 1.0f, 1.0f));
}

TEST(DstRectToViewport, FullScreenMapsToCanvas) {
    auto vp = dst_rect_to_viewport(0.0f, 0.0f, 1.0f, 1.0f, 1920, 1080);
    EXPECT_EQ(vp.x, 0);
    EXPECT_EQ(vp.y, 0);
    EXPECT_EQ(vp.w, 1920);
    EXPECT_EQ(vp.h, 1080);
}

TEST(DstRectToViewport, TopLeftQuadrantFlipsToBottomLeftOrigin) {
    // Top-left quadrant in UI coords -> upper-left in GL bottom-left coords.
    auto vp = dst_rect_to_viewport(0.0f, 0.0f, 0.5f, 0.5f, 100, 100);
    EXPECT_EQ(vp.x, 0);
    EXPECT_EQ(vp.w, 50);
    EXPECT_EQ(vp.h, 50);
    EXPECT_EQ(vp.y, 50);  // 100 - 0 - 50
}

TEST(DstRectToViewport, BottomRightQuadrant) {
    auto vp = dst_rect_to_viewport(0.5f, 0.5f, 0.5f, 0.5f, 100, 100);
    EXPECT_EQ(vp.x, 50);
    EXPECT_EQ(vp.w, 50);
    EXPECT_EQ(vp.h, 50);
    EXPECT_EQ(vp.y, 0);  // 100 - 50 - 50
}
