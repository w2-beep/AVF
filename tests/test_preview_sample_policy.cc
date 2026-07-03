#include <gtest/gtest.h>

#include <cstdint>

#include "avf/core/preview_sample_policy.h"

using avf::preview_fallback;
using avf::preview_is_exact;
using avf::preview_pts_distance;
using avf::PreviewFallback;

namespace {
constexpr int64_t MS  = 1'000'000LL;
constexpr int64_t TOL = 200 * MS;
}  // namespace

// ---- distance -------------------------------------------------------------

TEST(PreviewSamplePolicy, DistanceSymmetric) {
    EXPECT_EQ(preview_pts_distance(300 * MS, 100 * MS), 200 * MS);
    EXPECT_EQ(preview_pts_distance(100 * MS, 300 * MS), 200 * MS);
    EXPECT_EQ(preview_pts_distance(100 * MS, 100 * MS), 0);
}

TEST(PreviewSamplePolicy, DistanceNoPtsIsMax) {
    EXPECT_EQ(preview_pts_distance(100 * MS, INT64_MIN), INT64_MAX);
}

// ---- exact predicate ------------------------------------------------------

TEST(PreviewSamplePolicy, NotExactWhenNoFrame) {
    // got=false dominates regardless of other flags.
    EXPECT_FALSE(preview_is_exact(false, true, true, 0, TOL));
}

TEST(PreviewSamplePolicy, BracketedIsExactAtAnyDistance) {
    // Slow-mo: distance >> tolerance but bracketed -> exact.
    EXPECT_TRUE(preview_is_exact(true, true, false, 5'000 * MS, TOL));
}

TEST(PreviewSamplePolicy, EosIsExactAtAnyDistance) {
    EXPECT_TRUE(preview_is_exact(true, false, true, 5'000 * MS, TOL));
}

TEST(PreviewSamplePolicy, WithinToleranceIsExact) {
    EXPECT_TRUE(preview_is_exact(true, false, false, TOL, TOL));        // boundary inclusive
    EXPECT_TRUE(preview_is_exact(true, false, false, TOL - 1, TOL));
}

TEST(PreviewSamplePolicy, BeyondToleranceUnbracketedIsUnderrun) {
    EXPECT_FALSE(preview_is_exact(true, false, false, TOL + 1, TOL));
}

TEST(PreviewSamplePolicy, NoPtsDistanceIsNotExact) {
    EXPECT_FALSE(preview_is_exact(true, false, false, INT64_MAX, TOL));
}

// ---- fallback priority ----------------------------------------------------

TEST(PreviewSamplePolicy, FallbackPrefersProxyOverHoldLast) {
    // Interactive-seek smoothness: prefer the Scrub-Cache proxy at the seeked
    // position (converging to exact via a frame-ready repaint) over freezing on
    // the previous position's exact frame.
    EXPECT_EQ(preview_fallback(true, true, true), PreviewFallback::kProxy);
}

TEST(PreviewSamplePolicy, FallbackHoldLastWhenNoProxy) {
    EXPECT_EQ(preview_fallback(false, true, true), PreviewFallback::kHoldLast);
}

TEST(PreviewSamplePolicy, FallbackProxyWhenNoLast) {
    EXPECT_EQ(preview_fallback(true, false, true), PreviewFallback::kProxy);
}

TEST(PreviewSamplePolicy, FallbackColdAcceptWhenNoProxyNoLast) {
    EXPECT_EQ(preview_fallback(false, false, true), PreviewFallback::kColdAccept);
}

TEST(PreviewSamplePolicy, FallbackBlackWhenNothing) {
    EXPECT_EQ(preview_fallback(false, false, false), PreviewFallback::kBlack);
}
