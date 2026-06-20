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

// --- fit_clip_viewport (per-clip aspect preservation, the distortion bug) ---

TEST(FitClipViewport, LandscapeSourceIntoPortraitCanvasLetterboxes) {
    // 1920x1080 (16:9) full-screen into a 720x1280 portrait canvas. Must keep
    // 16:9, span the full width, and be centered vertically (bars top/bottom) —
    // NOT stretched to 720x1280.
    auto fv = fit_clip_viewport(0.0f, 0.0f, 1.0f, 1.0f, 1920, 1080, 720, 1280);
    EXPECT_TRUE(fv.visible);
    EXPECT_EQ(fv.vp.x, 0);
    EXPECT_EQ(fv.vp.w, 720);
    EXPECT_EQ(fv.vp.h, 405);            // 720 * 1080/1920
    EXPECT_EQ(fv.vp.y, (1280 - 405) / 2);  // centered
}

TEST(FitClipViewport, PortraitSourceIntoLandscapeCanvasPillarboxes) {
    auto fv = fit_clip_viewport(0.0f, 0.0f, 1.0f, 1.0f, 1080, 1920, 1920, 1080);
    EXPECT_TRUE(fv.visible);
    EXPECT_EQ(fv.vp.h, 1080);
    EXPECT_EQ(fv.vp.w, 607);                // 1080 * 1080/1920 ~= 607 (round half-up)
    EXPECT_EQ(fv.vp.y, 0);
    EXPECT_EQ(fv.vp.x, (1920 - 607) / 2);
}

TEST(FitClipViewport, MatchingAspectFillsCanvas) {
    auto fv = fit_clip_viewport(0.0f, 0.0f, 1.0f, 1.0f, 720, 1280, 720, 1280);
    EXPECT_TRUE(fv.visible);
    EXPECT_EQ(fv.vp.x, 0);
    EXPECT_EQ(fv.vp.y, 0);
    EXPECT_EQ(fv.vp.w, 720);
    EXPECT_EQ(fv.vp.h, 1280);
}

TEST(FitClipViewport, UnknownSourceDimsFillRect) {
    // src 0x0 -> fill the (full) rect, i.e. legacy stretch.
    auto fv = fit_clip_viewport(0.0f, 0.0f, 1.0f, 1.0f, 0, 0, 720, 1280);
    EXPECT_TRUE(fv.visible);
    EXPECT_EQ(fv.vp.w, 720);
    EXPECT_EQ(fv.vp.h, 1280);
}

TEST(FitClipViewport, FitsWithinSubRect) {
    // A landscape source into a top-half PIP rect of a square canvas: the fit
    // box is 1000x500, 16:9 source -> w=500*... actually fit into 1000x500.
    auto fv = fit_clip_viewport(0.0f, 0.0f, 1.0f, 0.5f, 1920, 1080, 1000, 1000);
    EXPECT_TRUE(fv.visible);
    // box is 1000 wide x 500 tall (top half). 16:9 into 1000x500:
    // dest wider (2.0 > 16/9) -> match height: h=500, w=trunc(500*1920/1080)=888.
    EXPECT_EQ(fv.vp.h, 500);
    EXPECT_EQ(fv.vp.w, 888);
}

TEST(FitClipViewport, ClampedAwayInvisible) {
    auto fv = fit_clip_viewport(1.5f, 0.0f, 0.4f, 1.0f, 1920, 1080, 720, 1280);
    EXPECT_FALSE(fv.visible);
}
