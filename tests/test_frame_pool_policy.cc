#include "avf/core/frame_pool_policy.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

using namespace avf;

// --- capacity / reuse ------------------------------------------------------

TEST(FramePoolPolicy, FullWhenAtOrOverBudget) {
    EXPECT_FALSE(frame_pool_full(0, 32));
    EXPECT_FALSE(frame_pool_full(31, 32));
    EXPECT_TRUE(frame_pool_full(32, 32));
    EXPECT_TRUE(frame_pool_full(33, 32));
}

TEST(FramePoolPolicy, TextureReusableOnlyWhenUnreferenced) {
    EXPECT_TRUE(frame_texture_reusable(0));
    EXPECT_TRUE(frame_texture_reusable(1));
    EXPECT_FALSE(frame_texture_reusable(2));
}

// --- pts queries -----------------------------------------------------------

TEST(FramePoolPolicy, LatestLePicksLargestNotExceeding) {
    std::vector<int64_t> pts = {100, 200, 300, 400};
    EXPECT_EQ(frame_pool_latest_le(pts.data(), pts.size(), 350), 2);  // 300
    EXPECT_EQ(frame_pool_latest_le(pts.data(), pts.size(), 400), 3);  // exact ok
    EXPECT_EQ(frame_pool_latest_le(pts.data(), pts.size(), 100), 0);
    EXPECT_EQ(frame_pool_latest_le(pts.data(), pts.size(), 50), -1);  // none <=
}

TEST(FramePoolPolicy, LatestLeUnorderedPoolStillWorks) {
    std::vector<int64_t> pts = {300, 100, 400, 200};  // insertion order, not sorted
    // target 250: candidates <=250 are 100(idx1), 200(idx3); largest is 200 -> idx3
    EXPECT_EQ(frame_pool_latest_le(pts.data(), pts.size(), 250), 3);
}

TEST(FramePoolPolicy, ExactMatchOrNone) {
    std::vector<int64_t> pts = {100, 200, 300};
    EXPECT_EQ(frame_pool_exact(pts.data(), pts.size(), 200), 1);
    EXPECT_EQ(frame_pool_exact(pts.data(), pts.size(), 250), -1);
}

TEST(FramePoolPolicy, AfterPicksSmallestStrictlyGreater) {
    std::vector<int64_t> pts = {100, 200, 300, 400};
    EXPECT_EQ(frame_pool_after(pts.data(), pts.size(), 200), 2);  // 300
    EXPECT_EQ(frame_pool_after(pts.data(), pts.size(), 50), 0);   // 100
    EXPECT_EQ(frame_pool_after(pts.data(), pts.size(), 400), -1); // none after
}

TEST(FramePoolPolicy, HasAfter) {
    std::vector<int64_t> pts = {100, 200, 300};
    EXPECT_TRUE(frame_pool_has_after(pts.data(), pts.size(), 250));
    EXPECT_FALSE(frame_pool_has_after(pts.data(), pts.size(), 300));
}

TEST(FramePoolPolicy, EmptyPool) {
    EXPECT_EQ(frame_pool_latest_le(nullptr, 0, 100), -1);
    EXPECT_EQ(frame_pool_exact(nullptr, 0, 100), -1);
    EXPECT_EQ(frame_pool_after(nullptr, 0, 100), -1);
    EXPECT_FALSE(frame_pool_has_after(nullptr, 0, 100));
}
