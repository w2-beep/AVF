#include <gtest/gtest.h>

#include <cstdlib>

#include "avf/core/aspect_fit.h"

using avf::aspect_fit;
using avf::FitRect;

TEST(AspectFit, EqualAspectFillsExactly) {
    const FitRect r = aspect_fit(1920, 1080, 1280, 720);
    EXPECT_EQ(r.x, 0);
    EXPECT_EQ(r.y, 0);
    EXPECT_EQ(r.w, 1280);
    EXPECT_EQ(r.h, 720);
}

TEST(AspectFit, SameDimensionsFillExactly) {
    const FitRect r = aspect_fit(1080, 1920, 1080, 1920);
    EXPECT_EQ(r.x, 0);
    EXPECT_EQ(r.y, 0);
    EXPECT_EQ(r.w, 1080);
    EXPECT_EQ(r.h, 1920);
}

TEST(AspectFit, LandscapeIntoPortraitLetterboxes) {
    // 1920x1080 (16:9) into 720x1280 portrait -> full width, bars top/bottom.
    const FitRect r = aspect_fit(1920, 1080, 720, 1280);
    EXPECT_EQ(r.w, 720);
    EXPECT_EQ(r.h, 405);            // 720 * 1080 / 1920
    EXPECT_EQ(r.x, 0);
    EXPECT_EQ(r.y, (1280 - 405) / 2);
    // Content never exceeds the destination.
    EXPECT_LE(r.y + r.h, 1280);
}

TEST(AspectFit, PortraitIntoLandscapePillarboxes) {
    // 1080x1920 (9:16) into 1280x720 landscape -> full height, bars left/right.
    const FitRect r = aspect_fit(1080, 1920, 1280, 720);
    EXPECT_EQ(r.h, 720);
    EXPECT_EQ(r.w, 405);            // 720 * 1080 / 1920
    EXPECT_EQ(r.y, 0);
    EXPECT_EQ(r.x, (1280 - 405) / 2);
    EXPECT_LE(r.x + r.w, 1280);
}

TEST(AspectFit, SquareIntoWide) {
    const FitRect r = aspect_fit(500, 500, 1600, 900);
    EXPECT_EQ(r.h, 900);
    EXPECT_EQ(r.w, 900);
    EXPECT_EQ(r.x, (1600 - 900) / 2);
    EXPECT_EQ(r.y, 0);
}

TEST(AspectFit, DegenerateInputsReturnFullDestination) {
    EXPECT_EQ(aspect_fit(0, 1080, 720, 1280).w, 720);
    EXPECT_EQ(aspect_fit(0, 1080, 720, 1280).h, 1280);
    EXPECT_EQ(aspect_fit(1920, 0, 720, 1280).w, 720);
    EXPECT_EQ(aspect_fit(1920, 1080, 0, 1280).w, 0);   // no valid destination
    EXPECT_EQ(aspect_fit(1920, 1080, 720, 0).h, 0);
}

TEST(AspectFit, ContentIsCenteredWithinDestination) {
    // Symmetric bars: left bar == right bar (within 1px rounding).
    const FitRect r = aspect_fit(1000, 200, 800, 800);   // very wide source
    const int right_bar = 800 - (r.x + r.w);
    EXPECT_LE(std::abs(r.x - right_bar), 1);
    const FitRect v = aspect_fit(200, 1000, 800, 800);   // very tall source
    const int bottom_bar = 800 - (v.y + v.h);
    EXPECT_LE(std::abs(v.y - bottom_bar), 1);
}
