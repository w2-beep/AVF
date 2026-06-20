#include <gtest/gtest.h>

#include <cstdint>

#include "avf/core/scrub_fill_plan.h"

using avf::scrub_dense_bounds;
using avf::scrub_dense_overlaps_clip;
using avf::scrub_fill_interval;
using avf::scrub_need_reseed;
using avf::scrub_next_sample_tl;
using avf::ScrubFillWindow;

namespace {
constexpr int64_t S  = 1'000'000'000LL;
constexpr int64_t MS = 1'000'000LL;
// center=50s, dense_span=10s, dense=100ms, coarse=1s.
ScrubFillWindow win(int64_t center_s = 50) {
    return ScrubFillWindow{center_s * S, 10 * S, 100 * MS, 1 * S};
}
}  // namespace

// ---- interval pick --------------------------------------------------------

TEST(ScrubFillPlan, DenseInsideWindow) {
    EXPECT_EQ(scrub_fill_interval(50 * S, win()), 100 * MS);        // at center
    EXPECT_EQ(scrub_fill_interval(55 * S, win()), 100 * MS);        // within span
    EXPECT_EQ(scrub_fill_interval(60 * S, win()), 100 * MS);        // span boundary
}

TEST(ScrubFillPlan, CoarseOutsideWindow) {
    EXPECT_EQ(scrub_fill_interval(61 * S, win()), 1 * S);           // just past span
    EXPECT_EQ(scrub_fill_interval(0, win()), 1 * S);                // far before
}

// ---- dense bounds + overlap ----------------------------------------------

TEST(ScrubFillPlan, DenseBounds) {
    auto b = scrub_dense_bounds(win());
    EXPECT_EQ(b.lo_ns, 40 * S);
    EXPECT_EQ(b.hi_ns, 60 * S);
}

TEST(ScrubFillPlan, OverlapWhenClipIntersectsWindow) {
    // clip [45s, 80s) overlaps [40s,60s].
    EXPECT_TRUE(scrub_dense_overlaps_clip(win(), 45 * S, 80 * S));
}

TEST(ScrubFillPlan, NoOverlapWhenClipBeyondWindow) {
    // clip [70s, 90s) is past hi=60s.
    EXPECT_FALSE(scrub_dense_overlaps_clip(win(), 70 * S, 90 * S));
    // clip [0, 30s) ends before lo=40s.
    EXPECT_FALSE(scrub_dense_overlaps_clip(win(), 0, 30 * S));
}

// ---- reseed predicate -----------------------------------------------------

TEST(ScrubFillPlan, ReseedWhenFarAndOverlapping) {
    // center 50s, cur cursor at 10s -> |50-10|=40s > 2*10s=20s.
    // clip [0,120s) overlaps; dense front src 39s > in 0.
    EXPECT_TRUE(scrub_need_reseed(win(), 10 * S, 0, 120 * S, 39 * S, 0));
}

TEST(ScrubFillPlan, NoReseedWhenCursorClose) {
    // cursor at 45s -> |50-45|=5s <= 20s threshold.
    EXPECT_FALSE(scrub_need_reseed(win(), 45 * S, 0, 120 * S, 39 * S, 0));
}

TEST(ScrubFillPlan, NoReseedWhenWindowMissesClip) {
    // window [40,60] doesn't overlap clip [70,120) -> never reseed (no spin).
    EXPECT_FALSE(scrub_need_reseed(win(), 10 * S, 70 * S, 120 * S, 39 * S, 0));
}

TEST(ScrubFillPlan, NoReseedWhenFrontAtOrBeforeInPoint) {
    // dense front maps to source 5s but clip in-point is 5s -> seek would not
    // advance past where streaming already is.
    EXPECT_FALSE(scrub_need_reseed(win(), 10 * S, 0, 120 * S, 5 * S, 5 * S));
}

// ---- next sample bump -----------------------------------------------------

TEST(ScrubFillPlan, NextSampleAddsInterval) {
    EXPECT_EQ(scrub_next_sample_tl(50 * S, 100 * MS, 100 * MS), 50 * S + 100 * MS);
}

TEST(ScrubFillPlan, NextSampleFallsBackOnNonPositive) {
    EXPECT_EQ(scrub_next_sample_tl(50 * S, 0, 100 * MS), 50 * S + 100 * MS);
    EXPECT_EQ(scrub_next_sample_tl(50 * S, -5, 100 * MS), 50 * S + 100 * MS);
}
