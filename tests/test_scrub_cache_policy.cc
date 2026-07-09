#include <gtest/gtest.h>

#include <cstdint>

#include "avf/core/scrub_cache_policy.h"

using avf::scrub_eviction_distance;
using avf::scrub_evict_before;
using avf::scrub_proxy_dims;
using avf::scrub_timeline_pts;

namespace {
constexpr int64_t MS = 1'000'000LL;
}

// ---- proxy downscale dims -------------------------------------------------

TEST(ScrubCachePolicy, ProxyDimsClampsLongEdge) {
    // 1920x1080, max 960 -> long edge 960, short scales proportionally.
    auto d = scrub_proxy_dims(1920, 1080, 960);
    EXPECT_EQ(d.w, 960);
    EXPECT_EQ(d.h, 540);
}

TEST(ScrubCachePolicy, ProxyDimsPortrait) {
    auto d = scrub_proxy_dims(1080, 1920, 960);
    EXPECT_EQ(d.w, 540);
    EXPECT_EQ(d.h, 960);
}

TEST(ScrubCachePolicy, ProxyDimsNoUpscale) {
    // Source already below max: keep 1:1.
    auto d = scrub_proxy_dims(320, 240, 960);
    EXPECT_EQ(d.w, 320);
    EXPECT_EQ(d.h, 240);
}

TEST(ScrubCachePolicy, ProxyDimsDefaultMaxWhenNonPositive) {
    auto d = scrub_proxy_dims(1920, 1080, 0);   // 0 -> default 960
    EXPECT_EQ(d.w, 960);
    EXPECT_EQ(d.h, 540);
}

TEST(ScrubCachePolicy, ProxyDimsFloorAtTwo) {
    // Extreme downscale never collapses to 0.
    auto d = scrub_proxy_dims(1000, 1, 10);
    EXPECT_GE(d.w, 2);
    EXPECT_GE(d.h, 2);
}

// ---- source -> timeline mapping -------------------------------------------

TEST(ScrubCachePolicy, TimelinePtsUniformSpeed) {
    // clip starts at 5s on timeline, in-point 2s in source, speed 1.
    // src 3s -> 5s + (3-2)/1 = 6s.
    EXPECT_EQ(scrub_timeline_pts(3000 * MS, 5000 * MS, 2000 * MS, 1.0),
              6000 * MS);
}

TEST(ScrubCachePolicy, TimelinePtsDoubleSpeedCompresses) {
    // speed 2x: 1s of source spans 0.5s of timeline.
    EXPECT_EQ(scrub_timeline_pts(3000 * MS, 5000 * MS, 2000 * MS, 2.0),
              5500 * MS);
}

TEST(ScrubCachePolicy, TimelinePtsHalfSpeedStretches) {
    EXPECT_EQ(scrub_timeline_pts(3000 * MS, 5000 * MS, 2000 * MS, 0.5),
              7000 * MS);
}

TEST(ScrubCachePolicy, TimelinePtsNonPositiveSpeedIsOne) {
    EXPECT_EQ(scrub_timeline_pts(3000 * MS, 5000 * MS, 2000 * MS, 0.0),
              scrub_timeline_pts(3000 * MS, 5000 * MS, 2000 * MS, 1.0));
}

// ---- eviction distance ----------------------------------------------------

TEST(ScrubCachePolicy, DistanceSymmetricAbs) {
    EXPECT_EQ(scrub_eviction_distance(7000 * MS, 5000 * MS), 2000 * MS);
    EXPECT_EQ(scrub_eviction_distance(3000 * MS, 5000 * MS), 2000 * MS);
}

TEST(ScrubCachePolicy, DistanceUnknownLayoutIsZero) {
    EXPECT_EQ(scrub_eviction_distance(INT64_MIN, 5000 * MS), 0);
}

// ---- eviction ranking -----------------------------------------------------

TEST(ScrubCachePolicy, EvictFarthestFirst) {
    // A farther from center than B -> A retires first (same protection tier).
    EXPECT_TRUE(scrub_evict_before(false, 3000 * MS, 10, false, 1000 * MS, 5));
    EXPECT_FALSE(scrub_evict_before(false, 1000 * MS, 10, false, 3000 * MS, 5));
}

TEST(ScrubCachePolicy, EvictTieBreaksByOlderSeq) {
    // Equal distance -> smaller (older) seq retires first (same tier).
    EXPECT_TRUE(scrub_evict_before(false, 2000 * MS, 5, false, 2000 * MS, 9));
    EXPECT_FALSE(scrub_evict_before(false, 2000 * MS, 9, false, 2000 * MS, 5));
}

TEST(ScrubCachePolicy, EvictUnprotectedBeforeProtected) {
    // An unprotected (dense) entry retires before a protected (coarse) one even
    // when the protected one is much farther from center.
    EXPECT_TRUE(scrub_evict_before(false, 100 * MS, 10, true, 9000 * MS, 5));
    EXPECT_FALSE(scrub_evict_before(true, 9000 * MS, 5, false, 100 * MS, 10));
    // Both protected -> falls back to distance ordering.
    EXPECT_TRUE(scrub_evict_before(true, 3000 * MS, 10, true, 1000 * MS, 5));
}
