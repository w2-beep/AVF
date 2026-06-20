#include "avf/core/project_resolution.h"

#include <gtest/gtest.h>

using namespace avf;

TEST(ResolveProjectResolution, ExplicitWins) {
    auto r = resolve_project_resolution(1920, 1080);
    EXPECT_EQ(r.width, 1920);
    EXPECT_EQ(r.height, 1080);
}

TEST(ResolveProjectResolution, DefaultWhenUnset) {
    auto r = resolve_project_resolution(0, 0);
    EXPECT_EQ(r.width, kDefaultProjectWidth);
    EXPECT_EQ(r.height, kDefaultProjectHeight);
    EXPECT_EQ(r.width, 720);
    EXPECT_EQ(r.height, 1280);
}

TEST(ResolveProjectResolution, DefaultWhenEitherDimNonPositive) {
    EXPECT_EQ(resolve_project_resolution(0, 1080).width, kDefaultProjectWidth);
    EXPECT_EQ(resolve_project_resolution(1920, 0).width, kDefaultProjectWidth);
    EXPECT_EQ(resolve_project_resolution(-1, -1).height, kDefaultProjectHeight);
}
