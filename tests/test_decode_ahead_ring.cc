#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "avf/core/decode_ahead_ring.h"

using avf::DecodeAheadPolicy;
using avf::ring_decode_wanted;
using avf::ring_evict_count;
using avf::ring_pick;
using avf::ring_reposition_keep;

namespace {
constexpr int64_t MS = 1'000'000LL;
DecodeAheadPolicy policy(int64_t ahead_ms = 500, std::size_t max = 24,
                         int64_t margin_ms = 120) {
    return DecodeAheadPolicy{ahead_ms * MS, max, margin_ms * MS};
}
}  // namespace

// ---- decode gate ----------------------------------------------------------

TEST(DecodeAheadRing, WantsWhenEmpty) {
    // Empty ring (max = INT64_MIN): zero depth, decode wanted.
    EXPECT_TRUE(ring_decode_wanted(false, 0, 0, INT64_MIN, policy()));
}

TEST(DecodeAheadRing, StopsAtEos) {
    EXPECT_FALSE(ring_decode_wanted(true, 0, 0, INT64_MIN, policy()));
}

TEST(DecodeAheadRing, StopsWhenDepthReached) {
    // playhead 0, farthest pts 500ms == ahead target -> stop.
    EXPECT_FALSE(ring_decode_wanted(false, 0, 5, 500 * MS, policy()));
    // 499ms < target -> still want.
    EXPECT_TRUE(ring_decode_wanted(false, 0, 5, 499 * MS, policy()));
}

TEST(DecodeAheadRing, StopsAtMemoryCeilingEvenIfShallow) {
    // Only 100ms of depth but 24 frames resident (e.g. high speed packs dense).
    EXPECT_FALSE(ring_decode_wanted(false, 0, 24, 100 * MS, policy()));
}

TEST(DecodeAheadRing, DepthMeasuredFromPlayhead) {
    // farthest pts 600ms, playhead 200ms -> depth 400ms < 500 -> want more.
    EXPECT_TRUE(ring_decode_wanted(false, 200 * MS, 5, 600 * MS, policy()));
    // playhead 50ms -> depth 550 >= 500 -> stop.
    EXPECT_FALSE(ring_decode_wanted(false, 50 * MS, 5, 600 * MS, policy()));
}

TEST(DecodeAheadRing, PlayheadBeyondRingMaxIsZeroDepth) {
    // Decode fell behind: farthest pts 100ms, playhead 300ms -> depth 0 -> want.
    EXPECT_TRUE(ring_decode_wanted(false, 300 * MS, 3, 100 * MS, policy()));
}

// ---- eviction -------------------------------------------------------------

TEST(DecodeAheadRing, EvictKeepsCoveringFrame) {
    // Frames at 0,100,200,300ms; playhead 250ms, margin 120 -> keep_after=130.
    // Pop while pts[next] <= 130: next=100<=130 pop; next=200>130 stop.
    std::vector<int64_t> pts = {0, 100 * MS, 200 * MS, 300 * MS};
    EXPECT_EQ(ring_evict_count(pts.data(), pts.size(), 250 * MS, policy()), 1u);
}

TEST(DecodeAheadRing, EvictNeverEmptiesRing) {
    // All frames far behind playhead: keep at least one.
    std::vector<int64_t> pts = {0, 10 * MS, 20 * MS};
    EXPECT_EQ(ring_evict_count(pts.data(), pts.size(), 10'000 * MS, policy()), 2u);
}

TEST(DecodeAheadRing, EvictNothingWhenAllAhead) {
    std::vector<int64_t> pts = {500 * MS, 600 * MS};
    EXPECT_EQ(ring_evict_count(pts.data(), pts.size(), 0, policy()), 0u);
}

TEST(DecodeAheadRing, EvictEnforcesMemoryCeiling) {
    // 5 frames all ahead of playhead but ceiling is 3 -> drop 2 oldest.
    std::vector<int64_t> pts = {100 * MS, 200 * MS, 300 * MS, 400 * MS, 500 * MS};
    EXPECT_EQ(ring_evict_count(pts.data(), pts.size(), 0, policy(500, 3)), 2u);
}

TEST(DecodeAheadRing, EvictSingleFrameStays) {
    std::vector<int64_t> pts = {0};
    EXPECT_EQ(ring_evict_count(pts.data(), pts.size(), 10'000 * MS, policy()), 0u);
}

// ---- pick / bracketed -----------------------------------------------------

TEST(DecodeAheadRing, PickLatestAtOrBefore) {
    std::vector<int64_t> pts = {0, 100 * MS, 200 * MS, 300 * MS};
    auto r = ring_pick(pts.data(), pts.size(), 150 * MS);
    EXPECT_EQ(r.index, 1u);        // 100ms is latest <= 150
    EXPECT_TRUE(r.bracketed);      // 200ms exists after -> exact
}

TEST(DecodeAheadRing, PickExactBoundaryIsInclusive) {
    std::vector<int64_t> pts = {0, 100 * MS, 200 * MS};
    auto r = ring_pick(pts.data(), pts.size(), 100 * MS);
    EXPECT_EQ(r.index, 1u);
    EXPECT_TRUE(r.bracketed);
}

TEST(DecodeAheadRing, PickAtOrBeyondMaxIsUnbracketed) {
    // t at/after the farthest frame: possible underrun, not bracketed.
    std::vector<int64_t> pts = {0, 100 * MS, 200 * MS};
    auto r = ring_pick(pts.data(), pts.size(), 250 * MS);
    EXPECT_EQ(r.index, 2u);
    EXPECT_FALSE(r.bracketed);
}

TEST(DecodeAheadRing, PickBeforeAllHoldsFront) {
    // t precedes every resident frame -> hold front, not exact.
    std::vector<int64_t> pts = {100 * MS, 200 * MS};
    auto r = ring_pick(pts.data(), pts.size(), 50 * MS);
    EXPECT_EQ(r.index, 0u);
    EXPECT_FALSE(r.bracketed);
}

TEST(DecodeAheadRing, PickSlowMoStillExact) {
    // Slow-mo: frames sit far apart in timeline; a bracketed pick is exact
    // regardless of distance.
    std::vector<int64_t> pts = {0, 1000 * MS, 2000 * MS};
    auto r = ring_pick(pts.data(), pts.size(), 700 * MS);
    EXPECT_EQ(r.index, 0u);
    EXPECT_TRUE(r.bracketed);
}

// ---- reposition keep (contiguity-aware drop after do_seek) ----------------

TEST(RingRepositionKeep, DropsFarStaleRunAfterBackwardSeek) {
    // Landed at ~2700ms; ring still holds the old forward run near 10.8s. Keep
    // only the committed landing frame; drop the seconds-ahead stale run.
    std::vector<int64_t> pts = {2700 * MS, 10800 * MS, 10833 * MS, 10866 * MS};
    EXPECT_EQ(ring_reposition_keep(pts.data(), pts.size(), 2700 * MS, 250 * MS),
              1u);
}

TEST(RingRepositionKeep, KeepsContiguousForwardRun) {
    // Small forward hop into an already-buffered contiguous region: the run is
    // adjacent (~33ms hops) so it is preserved (no needless re-warm).
    std::vector<int64_t> pts = {2200 * MS, 2233 * MS, 2266 * MS, 2300 * MS};
    EXPECT_EQ(ring_reposition_keep(pts.data(), pts.size(), 2200 * MS, 250 * MS),
              4u);
}

TEST(RingRepositionKeep, KeepsRunThenStopsAtHole) {
    // A short contiguous run followed by a decode hole: keep the run + landing,
    // drop everything from the hole onward.
    std::vector<int64_t> pts = {2000 * MS, 2033 * MS, 2066 * MS, 9000 * MS,
                                9033 * MS};
    EXPECT_EQ(ring_reposition_keep(pts.data(), pts.size(), 2000 * MS, 250 * MS),
              3u);
}

TEST(RingRepositionKeep, KeepsHistoryAndNoPtsFrames) {
    // INT64_MIN (no-pts) and behind-landing history frames sort to the front and
    // are always kept; the far ahead frame is dropped.
    std::vector<int64_t> pts = {INT64_MIN, 1000 * MS, 2000 * MS, 9000 * MS};
    EXPECT_EQ(ring_reposition_keep(pts.data(), pts.size(), 2000 * MS, 250 * MS),
              3u);
}

TEST(RingRepositionKeep, EmptyKeepsNothing) {
    EXPECT_EQ(ring_reposition_keep(nullptr, 0, 0, 250 * MS), 0u);
}
