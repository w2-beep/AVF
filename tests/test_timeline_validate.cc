#include "avf/core/timeline_validate.h"

#include <gtest/gtest.h>

#include "avf/core/clock_time.h"

using namespace avf;

namespace {
TimelineClipSpec clip(std::string track, int64_t in_ns, int64_t out_ns,
                      double speed, int64_t start_ns) {
    TimelineClipSpec c;
    c.track_id       = std::move(track);
    c.source_in      = ClockTime(in_ns);
    c.source_out     = out_ns < 0 ? kClockTimeNone : ClockTime(out_ns);
    c.speed          = speed;
    c.timeline_start = ClockTime(start_ns);
    return c;
}
}  // namespace

TEST(NormalizeTrackId, EmptyBecomesTrack0) {
    EXPECT_EQ(normalize_track_id(""), "track-0");
    EXPECT_EQ(normalize_track_id("v1"), "v1");
}

TEST(TimelineValidate, EmptyIsOk) {
    EXPECT_TRUE(validate_timeline_clips({}).ok);
}

TEST(TimelineValidate, SingleOpenEndedClipIsOk) {
    EXPECT_TRUE(validate_timeline_clips({clip("t", 0, -1, 1.0, 0)}).ok);
}

TEST(TimelineValidate, MultiClipTrackRequiresSourceOut) {
    auto r = validate_timeline_clips({
        clip("t", 0, 1000, 1.0, 0),
        clip("t", 0, -1, 1.0, 2000),  // open-ended on a multi-clip track
    });
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.error.find("source_out"), std::string::npos);
}

TEST(TimelineValidate, NonOverlappingClipsOk) {
    EXPECT_TRUE(validate_timeline_clips({
        clip("t", 0, 1000, 1.0, 0),
        clip("t", 0, 1000, 1.0, 1000),  // starts exactly where prev ends
    }).ok);
}

TEST(TimelineValidate, OverlappingClipsRejected) {
    auto r = validate_timeline_clips({
        clip("t", 0, 1000, 1.0, 0),
        clip("t", 0, 1000, 1.0, 500),  // starts before prev ends
    });
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.error.find("overlap"), std::string::npos);
}

TEST(TimelineValidate, SpeedShortensTimelineRangeSoNoOverlap) {
    // 2x speed halves the timeline length: [0,1000) source -> [0,500) timeline,
    // so a clip starting at 500 no longer overlaps (it would at speed 1).
    EXPECT_TRUE(validate_timeline_clips({
        clip("t", 0, 1000, 2.0, 0),
        clip("t", 0, 1000, 1.0, 500),
    }).ok);
}

TEST(TimelineValidate, DifferentTracksMayShareTimelineTime) {
    EXPECT_TRUE(validate_timeline_clips({
        clip("a", 0, 1000, 1.0, 0),
        clip("b", 0, 1000, 1.0, 0),  // same timeline span, different track
    }).ok);
}

TEST(TimelineValidate, OrderIndependent) {
    // Same overlap, clips supplied out of timeline order.
    auto r = validate_timeline_clips({
        clip("t", 0, 1000, 1.0, 500),
        clip("t", 0, 1000, 1.0, 0),
    });
    EXPECT_FALSE(r.ok);
}
