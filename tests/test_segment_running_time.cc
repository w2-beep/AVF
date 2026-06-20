#include <gtest/gtest.h>

#include "avf/core/clock_time.h"
#include "avf/core/event.h"
#include "avf/core/segment_running_time.h"

using avf::ClockTime;
using avf::kClockTimeNone;
using avf::Segment;
using avf::segment_position;
using avf::segment_running_time;

namespace {
constexpr int64_t S = 1'000'000'000LL;
ClockTime sec(double s) { return ClockTime::from_seconds(s); }
}  // namespace

// ---- forward: PTS -> running-time -----------------------------------------

TEST(SegmentRunningTime, ForwardIdentityRate) {
    Segment seg;  // rate 1, start/base none
    EXPECT_EQ(segment_running_time(seg, ClockTime(5 * S)), ClockTime(5 * S));
}

TEST(SegmentRunningTime, ForwardSubtractsStartAddsBase) {
    Segment seg;
    seg.start = ClockTime(2 * S);
    seg.base  = ClockTime(10 * S);
    // running = 10 + (5 - 2) = 13s.
    EXPECT_EQ(segment_running_time(seg, ClockTime(5 * S)), ClockTime(13 * S));
}

TEST(SegmentRunningTime, ForwardDoubleSpeedCompresses) {
    Segment seg;
    seg.rate = 2.0;
    // 4s of stream at 2x is 2s of running-time.
    EXPECT_EQ(segment_running_time(seg, ClockTime(4 * S)), sec(2.0));
}

TEST(SegmentRunningTime, ForwardHalfSpeedStretches) {
    Segment seg;
    seg.rate = 0.5;
    EXPECT_EQ(segment_running_time(seg, ClockTime(4 * S)), sec(8.0));
}

TEST(SegmentRunningTime, ForwardInvalidPtsIsNone) {
    Segment seg;
    EXPECT_EQ(segment_running_time(seg, kClockTimeNone), kClockTimeNone);
}

TEST(SegmentRunningTime, ForwardZeroRateTreatedAsOne) {
    Segment seg;
    seg.rate = 0.0;
    EXPECT_EQ(segment_running_time(seg, ClockTime(5 * S)), ClockTime(5 * S));
}

// ---- inverse: clock -> position -------------------------------------------

TEST(SegmentRunningTime, InverseIdentityRate) {
    Segment seg;
    // base_time 100s, now 105s -> running 5s -> position 5s.
    EXPECT_EQ(segment_position(seg, ClockTime(100 * S), ClockTime(105 * S)),
              ClockTime(5 * S));
}

TEST(SegmentRunningTime, InverseClampsBeforeSegmentBase) {
    Segment seg;
    seg.base  = ClockTime(10 * S);
    seg.start = ClockTime(3 * S);
    // running 4s < base 10s -> clamp to start.
    EXPECT_EQ(segment_position(seg, ClockTime(0), ClockTime(4 * S)),
              ClockTime(3 * S));
}

TEST(SegmentRunningTime, InverseDoubleSpeedExpands) {
    Segment seg;
    seg.rate = 2.0;
    // running 2s at 2x -> 4s of stream position.
    EXPECT_EQ(segment_position(seg, ClockTime(0), ClockTime(2 * S)), sec(4.0));
}

TEST(SegmentRunningTime, InverseInvalidBaseTimeIsNone) {
    Segment seg;
    EXPECT_EQ(segment_position(seg, kClockTimeNone, ClockTime(5 * S)),
              kClockTimeNone);
}

TEST(SegmentRunningTime, ForwardInverseRoundTrip) {
    Segment seg;
    seg.start = ClockTime(2 * S);
    seg.base  = ClockTime(0);
    seg.rate  = 2.0;
    const ClockTime pts     = ClockTime(6 * S);
    const ClockTime running = segment_running_time(seg, pts);
    // Treat running as (now - base_time) with base_time 0 -> recover pts.
    EXPECT_EQ(segment_position(seg, ClockTime(0), running), pts);
}
