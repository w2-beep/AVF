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

// --- cache_floor_covers_target ---------------------------------------------

TEST(CacheFloorCovers, WithinOneFrameCovers) {
    // The mid-clip scrub case: floor is ~half a frame below target (66733us vs
    // 79666us at 33366us/frame). Floor is THE covering frame — HIT ceiling-free.
    EXPECT_TRUE(cache_floor_covers_target(66'733'000, 79'666'000, 33'366'000));
    EXPECT_TRUE(cache_floor_covers_target(500, 500, 33'000'000));  // exact pts
}

TEST(CacheFloorCovers, OneFrameOrMoreDoesNotCover) {
    // A hole: the successor frame would land at/under target, so floor is stale
    // and the exact frame must be decoded (or bracketed by a cached ceiling).
    EXPECT_FALSE(cache_floor_covers_target(0, 33'000'000, 33'000'000));   // == frame
    EXPECT_FALSE(cache_floor_covers_target(0, 6'366'666'666LL, 33'000'000));  // far
}

TEST(CacheFloorCovers, NoFloorOrAboveTargetDoesNotCover) {
    EXPECT_FALSE(cache_floor_covers_target(INT64_MIN, 500, 33'000'000));
    EXPECT_FALSE(cache_floor_covers_target(600, 500, 33'000'000));  // above target
}

TEST(CacheFloorCovers, UnknownCadenceDoesNotCover) {
    // frame_dur unknown -> caller must keep the ceiling requirement.
    EXPECT_FALSE(cache_floor_covers_target(499, 500, 0));
    EXPECT_FALSE(cache_floor_covers_target(499, 500, -1));
}

// --- cache_next_is_contiguous (ADR-0045) -----------------------------------

TEST(CacheNextContiguous, AdjacentFrameIsContiguous) {
    // Next decoded frame ~1 frame duration ahead, within the gap bound.
    EXPECT_TRUE(cache_next_is_contiguous(1'000'000'000, 1'033'000'000, 100'000'000));
    EXPECT_TRUE(cache_next_is_contiguous(1'000'000'000, 1'100'000'000, 100'000'000));  // == gap
}

TEST(CacheNextContiguous, FarGopFrameIsNotContiguous) {
    // The regression case: cursor at end of GOP A (~2s), nearest cached-after is
    // GOP B many seconds ahead. Must be rejected so the caller streams forward.
    EXPECT_FALSE(cache_next_is_contiguous(2'000'000'000, 10'000'000'000, 100'000'000));
    EXPECT_FALSE(cache_next_is_contiguous(1'000'000'000, 1'200'000'000, 100'000'000));  // just over
}

TEST(CacheNextContiguous, NothingAfterIsNotContiguous) {
    EXPECT_FALSE(cache_next_is_contiguous(1'000'000'000, INT64_MIN, 100'000'000));
}

TEST(CacheNextContiguous, NoCursorAcceptsEarliest) {
    // Very first advance after open: no cursor, accept the earliest cached frame.
    EXPECT_TRUE(cache_next_is_contiguous(INT64_MIN, 0, 100'000'000));
    EXPECT_TRUE(cache_next_is_contiguous(INT64_MIN, 5'000'000'000, 100'000'000));
}

TEST(CacheNextContiguous, NonSuccessorIsNotContiguous) {
    EXPECT_FALSE(cache_next_is_contiguous(1'000'000'000, 1'000'000'000, 100'000'000));  // equal
    EXPECT_FALSE(cache_next_is_contiguous(1'000'000'000, 900'000'000, 100'000'000));    // behind
}

// --- contiguity_gap_ns (ADR-0045, single gap definition) -------------------

TEST(ContiguityGap, KnownCadenceIsThreeFrames) {
    EXPECT_EQ(contiguity_gap_ns(33'000'000), 99'000'000);   // ~30fps -> 3 frames
    EXPECT_EQ(contiguity_gap_ns(16'000'000), 48'000'000);   // ~60fps -> 3 frames
}

TEST(ContiguityGap, UnknownCadenceFallsBackToFixedSpan) {
    EXPECT_EQ(contiguity_gap_ns(0), 100'000'000);
    EXPECT_EQ(contiguity_gap_ns(-1), 100'000'000);
}

// --- seek_prefer_forward_decode (ADR-0045) ---------------------------------

namespace {
// 30fps cadence; conservative knobs used at the call site.
constexpr int64_t kDur = 33'000'000;   // ~33ms/frame
constexpr int64_t kMaxFwd = 60;        // ~1 GOP hard cap
constexpr int64_t kFlushEq = 2;        // ~45ms flush ≈ 1-2 frames
}  // namespace

TEST(PreferForward, SameGopForwardStreamsForward) {
    // k==0: keyframe is at/before the cursor, so forward always beats seek.
    const int64_t cursor = 10 * kDur, target = 15 * kDur, kf = 8 * kDur;
    EXPECT_TRUE(seek_prefer_forward_decode(cursor, target, kf, kDur,
                                           kMaxFwd, kFlushEq));
}

TEST(PreferForward, JustAcrossBoundaryStillForward) {
    // k>=1 but cursor is only ~1 frame before the boundary → flush not worth it.
    const int64_t kf = 12 * kDur;                 // boundary between cursor,target
    const int64_t cursor = 11 * kDur, target = 13 * kDur;
    // fwd = 2 ; from_kf = 1 ; 2 <= flush(2)+1 → forward.
    EXPECT_TRUE(seek_prefer_forward_decode(cursor, target, kf, kDur,
                                           kMaxFwd, kFlushEq));
}

TEST(PreferForward, FarBehindBoundarySeeks) {
    // cursor far before a boundary near target → seek (K..target) is cheaper.
    const int64_t kf = 40 * kDur;
    const int64_t cursor = 10 * kDur, target = 41 * kDur;
    // fwd = 31 ; from_kf = 1 ; 31 <= 2+1? no → seek.
    EXPECT_FALSE(seek_prefer_forward_decode(cursor, target, kf, kDur,
                                            kMaxFwd, kFlushEq));
}

TEST(PreferForward, BeyondHardCapSeeks) {
    // Even if the cost formula favoured forward, the hard cap forces a seek.
    const int64_t cursor = 0, target = 200 * kDur, kf = 0;  // k==0 (would-be forward)
    EXPECT_FALSE(seek_prefer_forward_decode(cursor, target, kf, kDur,
                                            kMaxFwd, kFlushEq));
}

TEST(PreferForward, BackwardAlwaysSeeks) {
    EXPECT_FALSE(seek_prefer_forward_decode(20 * kDur, 5 * kDur, 4 * kDur, kDur,
                                            kMaxFwd, kFlushEq));
}

TEST(PreferForward, NoIndexDegradesToSeek) {
    EXPECT_FALSE(seek_prefer_forward_decode(10 * kDur, 12 * kDur, INT64_MIN, kDur,
                                            kMaxFwd, kFlushEq));
}

TEST(PreferForward, NoCursorOrUnknownCadenceSeeks) {
    EXPECT_FALSE(seek_prefer_forward_decode(INT64_MIN, 12 * kDur, 8 * kDur, kDur,
                                            kMaxFwd, kFlushEq));
    EXPECT_FALSE(seek_prefer_forward_decode(10 * kDur, 12 * kDur, 8 * kDur,
                                            /*frame_dur=*/0, kMaxFwd, kFlushEq));
}
