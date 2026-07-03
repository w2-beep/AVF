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

// --- byte budget + GOP-aware LRU eviction (ADR-0045) -----------------------

TEST(FramePoolPolicy, OverBudgetOnlyWhenStrictlyExceeded) {
    EXPECT_FALSE(frame_pool_over_budget(0, 256));
    EXPECT_FALSE(frame_pool_over_budget(256, 256));   // exactly at budget is OK
    EXPECT_TRUE(frame_pool_over_budget(257, 256));
}

TEST(FramePoolPolicy, LruGroupPicksSmallestStamp) {
    // Two resident groups: A (stamp 1) older than B (stamp 2). A must go first.
    std::vector<int64_t> groups = {1000, 1000, 2000, 2000};
    std::vector<int64_t> stamps = {1, 1, 2, 2};
    EXPECT_EQ(frame_pool_lru_group(groups.data(), stamps.data(), groups.size(),
                                   /*protect=*/INT64_MIN),
              1000);
}

TEST(FramePoolPolicy, LruGroupNeverEvictsProtectedGroup) {
    // The oldest group (1000) is the one being filled → protect it; evict 2000.
    std::vector<int64_t> groups = {1000, 1000, 2000, 2000};
    std::vector<int64_t> stamps = {1, 1, 2, 2};
    EXPECT_EQ(frame_pool_lru_group(groups.data(), stamps.data(), groups.size(),
                                   /*protect=*/1000),
              2000);
}

TEST(FramePoolPolicy, LruGroupReturnsSentinelWhenOnlyProtectedRemains) {
    // Every resident frame belongs to the protected (currently-filling) group:
    // no whole group can be evicted → sentinel, caller FIFO-trims instead.
    std::vector<int64_t> groups = {1000, 1000, 1000};
    std::vector<int64_t> stamps = {5, 5, 5};
    EXPECT_EQ(frame_pool_lru_group(groups.data(), stamps.data(), groups.size(),
                                   /*protect=*/1000),
              INT64_MIN);
}

TEST(FramePoolPolicy, LruGroupThreeGroupsMiddleProtected) {
    // Groups A(1) B(2) C(3); B protected. A is the LRU unprotected group.
    std::vector<int64_t> groups = {10, 20, 20, 30, 30, 30};
    std::vector<int64_t> stamps = {1, 2, 2, 3, 3, 3};
    EXPECT_EQ(frame_pool_lru_group(groups.data(), stamps.data(), groups.size(),
                                   /*protect=*/20),
              10);
}

TEST(FramePoolPolicy, LruGroupEmptyPool) {
    EXPECT_EQ(frame_pool_lru_group(nullptr, nullptr, 0, INT64_MIN), INT64_MIN);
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
