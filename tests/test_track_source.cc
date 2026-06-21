#include "avf/core/track_source.h"

#include <gtest/gtest.h>

#include <cstdint>

using namespace avf;

// --- clamp_source_time_ns --------------------------------------------------

TEST(TrackSourceClamp, NegativeMapsToZero) {
    EXPECT_EQ(clamp_source_time_ns(-5, 1000), 0);
}

TEST(TrackSourceClamp, InsideRangePassesThrough) {
    EXPECT_EQ(clamp_source_time_ns(400, 1000), 400);
}

TEST(TrackSourceClamp, AtOrPastDurationCapsToLastInstant) {
    EXPECT_EQ(clamp_source_time_ns(1000, 1000), 999);
    EXPECT_EQ(clamp_source_time_ns(5000, 1000), 999);
}

TEST(TrackSourceClamp, UnknownDurationAppliesLowerBoundOnly) {
    EXPECT_EQ(clamp_source_time_ns(9'999, 0), 9'999);
    EXPECT_EQ(clamp_source_time_ns(-1, 0), 0);
    EXPECT_EQ(clamp_source_time_ns(9'999, -3), 9'999);  // negative duration == unknown
}

// --- seek_landing_observe --------------------------------------------------

TEST(SeekLanding, FirstFrameRecordedOnce) {
    SeekLanding s;
    auto r0 = seek_landing_observe(s, 100, 500);
    EXPECT_TRUE(r0.is_first);
    EXPECT_TRUE(r0.is_target);   // 100 <= 500
    EXPECT_FALSE(r0.stop);
    auto r1 = seek_landing_observe(s, 200, 500);
    EXPECT_FALSE(r1.is_first);   // first already set
    EXPECT_TRUE(r1.is_target);   // 200 > 100 and <= 500
    EXPECT_EQ(s.first_pts, 100);
    EXPECT_EQ(s.target_pts, 200);
}

TEST(SeekLanding, TargetTracksLatestAtOrUnderTarget) {
    SeekLanding s;
    (void)seek_landing_observe(s, 100, 500);
    (void)seek_landing_observe(s, 480, 500);
    (void)seek_landing_observe(s, 500, 500);  // exactly target -> still <=
    EXPECT_EQ(s.target_pts, 500);
}

TEST(SeekLanding, OvershootSignalsStopAndDoesNotBecomeTarget) {
    SeekLanding s;
    (void)seek_landing_observe(s, 100, 500);
    auto r = seek_landing_observe(s, 600, 500);  // past target
    EXPECT_TRUE(r.stop);
    EXPECT_FALSE(r.is_target);
    EXPECT_TRUE(r.is_first == false);
    EXPECT_EQ(s.target_pts, 100);  // unchanged
    EXPECT_EQ(s.first_pts, 100);
}

TEST(SeekLanding, FirstFrameAlreadyPastTargetIsFirstAndStop) {
    SeekLanding s;
    auto r = seek_landing_observe(s, 600, 500);
    EXPECT_TRUE(r.is_first);
    EXPECT_FALSE(r.is_target);
    EXPECT_TRUE(r.stop);
}

// --- seek_landing_choose ---------------------------------------------------

TEST(SeekLandingChoose, PrefersTargetWhenPresent) {
    SeekLanding s;
    s.target_pts = 480; s.has_target = true;
    s.first_pts  = 100; s.has_first  = true;
    EXPECT_EQ(seek_landing_choose(s, 500, 100), SeekLandingPick::Target);
}

TEST(SeekLandingChoose, NearFutureFirstWithinTolerance) {
    SeekLanding s;
    s.first_pts = 520; s.has_first = true;  // no target (all decoded after T)
    EXPECT_EQ(seek_landing_choose(s, 500, 100), SeekLandingPick::NearFutureFirst);
}

TEST(SeekLandingChoose, RejectsDistantFirst) {
    SeekLanding s;
    s.first_pts = 900; s.has_first = true;  // far in the future
    EXPECT_EQ(seek_landing_choose(s, 500, 100), SeekLandingPick::None);
}

TEST(SeekLandingChoose, NothingDecodedIsNone) {
    SeekLanding s;
    EXPECT_EQ(seek_landing_choose(s, 500, 100), SeekLandingPick::None);
}

TEST(SeekLandingChoose, FirstBeforeTargetWithoutTargetIsRejected) {
    // first_pts < target but no target recorded shouldn't happen via observe,
    // but choose must not accept a past frame as near-future.
    SeekLanding s;
    s.first_pts = 400; s.has_first = true;  // < target, no target recorded
    EXPECT_EQ(seek_landing_choose(s, 500, 100), SeekLandingPick::None);
}

TEST(SeekLanding, MinPtsFrameNotMistakenForNone) {
    // A frame whose pts is the missing-pts sentinel must still count as observed
    // (the flags, not the sentinel, track presence).
    SeekLanding s;
    auto r = seek_landing_observe(s, INT64_MIN, 500);
    EXPECT_TRUE(r.is_first);
    EXPECT_TRUE(r.is_target);   // INT64_MIN <= 500
    EXPECT_TRUE(s.has_first);
    EXPECT_TRUE(s.has_target);
    auto r2 = seek_landing_observe(s, 100, 500);
    EXPECT_FALSE(r2.is_first);  // first already recorded despite sentinel pts
}

// --- seek_frame_is_stale ---------------------------------------------------

TEST(SeekStale, WithinToleranceIsFresh) {
    EXPECT_FALSE(seek_frame_is_stale(1000, 1050, 100));
    EXPECT_FALSE(seek_frame_is_stale(1000, 950, 100));
}

TEST(SeekStale, BeyondToleranceEitherDirectionIsStale) {
    EXPECT_TRUE(seek_frame_is_stale(1000, 1200, 100));
    EXPECT_TRUE(seek_frame_is_stale(1000, 800, 100));
}

// --- cache_floor_is_exact --------------------------------------------------

TEST(CacheFloorExact, FloorWithinToleranceIsExact) {
    // Genuine immediate predecessor (one frame interval below target).
    EXPECT_TRUE(cache_floor_is_exact(467, 500, 100));
    EXPECT_TRUE(cache_floor_is_exact(500, 500, 100));   // exact pts, gap 0
    EXPECT_TRUE(cache_floor_is_exact(400, 500, 100));   // gap == tolerance
}

TEST(CacheFloorExact, FarFloorIsNotExact) {
    // The hole case: floor is frame 0, target is seconds away. This must be
    // rejected so the source re-decodes and lands the cursor on target.
    EXPECT_FALSE(cache_floor_is_exact(0, 6'366'666'666LL, 100'000'000LL));
    EXPECT_FALSE(cache_floor_is_exact(399, 500, 100));  // just past tolerance
}

TEST(CacheFloorExact, NoFloorIsNotExact) {
    EXPECT_FALSE(cache_floor_is_exact(INT64_MIN, 500, 100));
}

TEST(CacheFloorExact, FloorAboveTargetIsNotExact) {
    // Defensive: a "floor" above target is not a valid predecessor.
    EXPECT_FALSE(cache_floor_is_exact(600, 500, 100));
}
