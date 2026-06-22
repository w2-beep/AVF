#include <gtest/gtest.h>

#include "avf/core/placed_clip_map.h"

using avf::ClipTimeMap;
using avf::ClockTime;
using avf::PlacedClipMap;
using avf::SpeedPoint;
using avf::kClockTimeNone;

namespace {

constexpr int64_t kSec = 1'000'000'000LL;
constexpr int64_t kTolNs = 1000;  // 1 µs, matches ClipTimeMap interior tolerance

}  // namespace

TEST(PlacedClipMap, TimelineEndIsStartPlusDerivedDuration) {
    // 10 s source at 2x => 5 s timeline, placed at t=3s.
    PlacedClipMap p(ClockTime(0), ClockTime(10 * kSec), 2.0, ClockTime(3 * kSec));

    EXPECT_EQ(p.timeline_start().nanoseconds(), 3 * kSec);
    EXPECT_EQ(p.duration().nanoseconds(), 5 * kSec);
    EXPECT_EQ(p.timeline_end().nanoseconds(), 8 * kSec);
}

TEST(PlacedClipMap, ContainsUsesAbsoluteTimeline) {
    PlacedClipMap p(ClockTime(0), ClockTime(4 * kSec), 1.0, ClockTime(2 * kSec));
    // [2s, 6s)
    EXPECT_FALSE(p.contains(ClockTime(2 * kSec - 1)));
    EXPECT_TRUE(p.contains(ClockTime(2 * kSec)));
    EXPECT_TRUE(p.contains(ClockTime(6 * kSec - 1)));
    EXPECT_FALSE(p.contains(ClockTime(6 * kSec)));
}

TEST(PlacedClipMap, AbsoluteRemapFoldsInTimelineStart) {
    // Trimmed [1s, 3s) at 2x => 1 s timeline, placed at t=5s. Source is absolute.
    PlacedClipMap p(ClockTime(1 * kSec), ClockTime(3 * kSec), 2.0, ClockTime(5 * kSec));

    // Clip start (timeline 5s) maps to source_in (1s).
    EXPECT_EQ(p.source_at_timeline(ClockTime(5 * kSec)).nanoseconds(), 1 * kSec);
    // Clip end (timeline 6s) maps to source_out (3s).
    EXPECT_EQ(p.source_at_timeline(ClockTime(6 * kSec)).nanoseconds(), 3 * kSec);
    // Mid-timeline (5.5s) -> mid-source (2s).
    EXPECT_NEAR(p.source_at_timeline(ClockTime(5'500'000'000LL)).nanoseconds(),
                2 * kSec, kTolNs);

    // Inverse: source 1s -> timeline 5s; source 3s -> timeline 6s.
    EXPECT_EQ(p.timeline_of_source(ClockTime(1 * kSec)).nanoseconds(), 5 * kSec);
    EXPECT_EQ(p.timeline_of_source(ClockTime(3 * kSec)).nanoseconds(), 6 * kSec);
}

TEST(PlacedClipMap, RoundTripTimelineSourceTimeline) {
    PlacedClipMap p(ClockTime(0), ClockTime(10 * kSec), 2.0, ClockTime(7 * kSec));
    for (int64_t t = 7 * kSec; t <= 12 * kSec; t += 137'000'000LL) {
        const ClockTime src  = p.source_at_timeline(ClockTime(t));
        const ClockTime back = p.timeline_of_source(src);
        EXPECT_NEAR(back.nanoseconds(), t, kTolNs) << "t=" << t;
    }
}

TEST(PlacedClipMap, SpeedAtTimelineMatchesRelativeMap) {
    PlacedClipMap p(ClockTime(0), ClockTime(10 * kSec), 0.5, ClockTime(4 * kSec));
    EXPECT_NEAR(p.speed_at_timeline(ClockTime(5 * kSec)), 0.5, 1e-6);
}

TEST(PlacedClipMap, MatchesClipTimeMapPlusOffset) {
    // PlacedClipMap must be exactly ClipTimeMap shifted by timeline_start.
    const ClockTime in(2 * kSec), out(8 * kSec), start(11 * kSec);
    const double speed = 1.5;
    PlacedClipMap p(in, out, speed, start);
    ClipTimeMap m(in, out, speed);

    for (int64_t rel = 0; rel <= m.timeline_duration().nanoseconds(); rel += 100'000'000LL) {
        const ClockTime abs(start.nanoseconds() + rel);
        EXPECT_EQ(p.source_at_timeline(abs).nanoseconds(),
                  m.source_at(ClockTime(rel)).nanoseconds()) << "rel=" << rel;
    }
}

TEST(PlacedClipMap, UnresolvedSourceOutIsZeroLengthPlacement) {
    // Single-clip "to end" before a decoder resolves source_out: timeline_end
    // collapses to timeline_start so extent/active-clip checks degrade safely.
    PlacedClipMap p(ClockTime(0), kClockTimeNone, 2.0, ClockTime(3 * kSec));
    EXPECT_EQ(p.timeline_end().nanoseconds(), 3 * kSec);
    EXPECT_EQ(p.duration().nanoseconds(), 0);
    EXPECT_FALSE(p.contains(ClockTime(3 * kSec)));
}

TEST(PlacedClipMap, FreezeHoldsSourceAcrossPlacedSpan) {
    // Freeze source 2s for 3s of timeline, placed at t=5s (ADR-0032).
    PlacedClipMap p = PlacedClipMap::freeze(ClockTime(2 * kSec), ClockTime(3 * kSec),
                                            ClockTime(5 * kSec));

    EXPECT_EQ(p.timeline_start().nanoseconds(), 5 * kSec);
    EXPECT_EQ(p.duration().nanoseconds(), 3 * kSec);
    EXPECT_EQ(p.timeline_end().nanoseconds(), 8 * kSec);

    // Every absolute timeline-time in the placed span resolves to the held frame.
    EXPECT_EQ(p.source_at_timeline(ClockTime(5 * kSec)).nanoseconds(), 2 * kSec);
    EXPECT_EQ(p.source_at_timeline(ClockTime(6'500'000'000LL)).nanoseconds(), 2 * kSec);
    EXPECT_TRUE(p.contains(ClockTime(7 * kSec)));
    EXPECT_FALSE(p.contains(ClockTime(8 * kSec)));
}

TEST(PlacedClipMap, UniformCurveConstructorAgrees) {
    // The curve constructor with a constant curve equals the scalar constructor.
    PlacedClipMap scalar(ClockTime(0), ClockTime(6 * kSec), 3.0, ClockTime(kSec));
    PlacedClipMap curve(ClockTime(0), ClockTime(6 * kSec),
                        std::vector<SpeedPoint>{{0.0, 3.0}, {1.0, 3.0}}, ClockTime(kSec));
    EXPECT_EQ(scalar.timeline_end().nanoseconds(), curve.timeline_end().nanoseconds());
}
