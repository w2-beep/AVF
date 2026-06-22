#include <gtest/gtest.h>

#include "avf/core/clip_time_map.h"

using avf::ClipTimeMap;
using avf::ClockTime;
using avf::SpeedPoint;

namespace {

constexpr int64_t kSec = 1'000'000'000LL;

// Generous tolerance for double-accumulated interior interpolation (1 µs).
constexpr int64_t kTolNs = 1000;

}  // namespace

TEST(ClipTimeMap, UniformFastDegeneratesToLinear) {
    // 10 s of source at 2x => 5 s on the timeline.
    ClipTimeMap m(ClockTime(0), ClockTime(10 * kSec), 2.0);

    EXPECT_EQ(m.timeline_duration().nanoseconds(), 5 * kSec);
    EXPECT_EQ(m.source_at(ClockTime(0)).nanoseconds(), 0);
    EXPECT_EQ(m.source_at(m.timeline_duration()).nanoseconds(), 10 * kSec);
    EXPECT_NEAR(m.source_at(ClockTime(2'500'000'000LL)).nanoseconds(),
                5 * kSec, kTolNs);  // mid-timeline -> mid-source
    EXPECT_NEAR(m.speed_at(ClockTime(kSec)), 2.0, 1e-6);
}

TEST(ClipTimeMap, UniformSlowDegeneratesToLinear) {
    // 4 s of source at 0.5x => 8 s on the timeline.
    ClipTimeMap m(ClockTime(0), ClockTime(4 * kSec), 0.5);

    EXPECT_EQ(m.timeline_duration().nanoseconds(), 8 * kSec);
    EXPECT_EQ(m.source_at(m.timeline_duration()).nanoseconds(), 4 * kSec);
    EXPECT_NEAR(m.source_at(ClockTime(4 * kSec)).nanoseconds(), 2 * kSec, kTolNs);
    EXPECT_NEAR(m.speed_at(ClockTime(kSec)), 0.5, 1e-6);
}

TEST(ClipTimeMap, SourceInOffsetRespected) {
    // Trimmed [1s, 3s) at 2x => 1 s on the timeline; source is absolute.
    ClipTimeMap m(ClockTime(1 * kSec), ClockTime(3 * kSec), 2.0);

    EXPECT_EQ(m.timeline_duration().nanoseconds(), 1 * kSec);
    EXPECT_EQ(m.source_at(ClockTime(0)).nanoseconds(), 1 * kSec);
    EXPECT_EQ(m.source_at(m.timeline_duration()).nanoseconds(), 3 * kSec);
    EXPECT_NEAR(m.source_at(ClockTime(500'000'000LL)).nanoseconds(),
                2 * kSec, kTolNs);
}

TEST(ClipTimeMap, RoundTripTimelineSourceTimeline) {
    ClipTimeMap m(ClockTime(0), ClockTime(10 * kSec), 2.0);
    for (int64_t t = 0; t <= 5 * kSec; t += 137'000'000LL) {
        const ClockTime src = m.source_at(ClockTime(t));
        const ClockTime back = m.timeline_at(src);
        EXPECT_NEAR(back.nanoseconds(), t, kTolNs) << "t=" << t;
    }
}

TEST(ClipTimeMap, FaithfulAtExtremeSpeed) {
    // ClipTimeMap does not impose the authoring clamp; it maps 10x faithfully.
    ClipTimeMap m(ClockTime(0), ClockTime(10 * kSec), 10.0);
    EXPECT_EQ(m.timeline_duration().nanoseconds(), 1 * kSec);
    EXPECT_NEAR(m.speed_at(ClockTime(500'000'000LL)), 10.0, 1e-6);
}

TEST(ClipTimeMap, OutOfRangeClampsToEndpoints) {
    ClipTimeMap m(ClockTime(0), ClockTime(4 * kSec), 1.0);
    EXPECT_EQ(m.source_at(ClockTime(-kSec)).nanoseconds(), 0);
    EXPECT_EQ(m.source_at(ClockTime(100 * kSec)).nanoseconds(), 4 * kSec);
}

TEST(ClipTimeMap, ZeroLengthClipIsWellDefined) {
    ClipTimeMap m(ClockTime(2 * kSec), ClockTime(2 * kSec), 2.0);
    EXPECT_EQ(m.timeline_duration().nanoseconds(), 0);
    EXPECT_EQ(m.source_at(ClockTime(0)).nanoseconds(), 2 * kSec);
    EXPECT_NEAR(m.speed_at(ClockTime(0)), 1.0, 1e-6);
}

TEST(ClipTimeMap, FreezeHoldsSourceConstantForDuration) {
    // A Freeze holds the frame at source 2s, still, for 3s of timeline (ADR-0032).
    ClipTimeMap m = ClipTimeMap::freeze(ClockTime(2 * kSec), ClockTime(3 * kSec));

    EXPECT_EQ(m.timeline_duration().nanoseconds(), 3 * kSec);
    EXPECT_EQ(m.source_at(ClockTime(0)).nanoseconds(), 2 * kSec);
    EXPECT_EQ(m.source_at(ClockTime(1'500'000'000LL)).nanoseconds(), 2 * kSec);
    EXPECT_EQ(m.source_at(m.timeline_duration()).nanoseconds(), 2 * kSec);
}

TEST(ClipTimeMap, FreezeConsumesNoSourcePerTimeline) {
    // Source is constant across the hold, so local Speed (source per timeline) is 0.
    ClipTimeMap m = ClipTimeMap::freeze(ClockTime(2 * kSec), ClockTime(3 * kSec));
    EXPECT_NEAR(m.speed_at(ClockTime(0)), 0.0, 1e-9);
    EXPECT_NEAR(m.speed_at(ClockTime(1'500'000'000LL)), 0.0, 1e-9);
}

TEST(ClipTimeMap, VariableCurveSlowThenFast) {
    // 10 s source: 0.5x over the first half, 2x over the second.
    // timeline = 5s/0.5 ... integral; just assert monotonic + endpoint + that
    // the slow region occupies more timeline than the fast region.
    ClipTimeMap m(ClockTime(0), ClockTime(10 * kSec),
                  std::vector<SpeedPoint>{{0.0, 0.5}, {0.5, 0.5},
                                          {0.5, 2.0}, {1.0, 2.0}});
    const int64_t dur = m.timeline_duration().nanoseconds();
    // first 5 s of source (0.5x) -> 10 s timeline; last 5 s (2x) -> 2.5 s.
    // A hard speed discontinuity is the worst case for the ~10 ms grid (the cell
    // straddling the step smears it by up to ~half a cell); real curves are
    // smooth, so allow a couple of grid cells of slack here.
    EXPECT_NEAR(dur, 12'500'000'000LL, 20'000'000LL);
    // monotonic source as timeline advances
    int64_t prev = -1;
    for (int64_t t = 0; t <= dur; t += dur / 20) {
        const int64_t s = m.source_at(ClockTime(t)).nanoseconds();
        EXPECT_GE(s, prev);
        prev = s;
    }
}
