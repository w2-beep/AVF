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

TimelineClipSpec freeze_clip(std::string track, int64_t in_ns, int64_t freeze_ns,
                             int64_t start_ns) {
    TimelineClipSpec c;
    c.track_id        = std::move(track);
    c.source_in       = ClockTime(in_ns);
    c.source_out      = kClockTimeNone;   // ignored for a Freeze
    c.speed           = 1.0;
    c.timeline_start  = ClockTime(start_ns);
    c.still_duration  = ClockTime(freeze_ns);
    return c;
}

TimelineTransitionSpec txn(std::string track, size_t after, int64_t dur_ns) {
    TimelineTransitionSpec t;
    t.track_id         = std::move(track);
    t.after_clip_index = after;
    t.duration         = ClockTime(dur_ns);
    return t;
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

TEST(TimelineValidate, FreezeClipNeedsNoSourceOutOnMultiClipTrack) {
    // A Freeze (ADR-0032) has no source_out; its extent is freeze_duration, so it
    // is well-defined on a multi-clip track and must not trip the source_out rule.
    EXPECT_TRUE(validate_timeline_clips({
        clip("t", 0, 1000, 1.0, 0),
        freeze_clip("t", 500, 2000, 1000),  // [1000, 3000) on the timeline
    }).ok);
}

TEST(TimelineValidate, FreezeExtentUsesFreezeDurationForOverlap) {
    // The freeze occupies [1000, 3000); a next clip starting at 2500 overlaps it.
    auto r = validate_timeline_clips({
        freeze_clip("t", 500, 2000, 1000),
        clip("t", 0, 1000, 1.0, 2500),
    });
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.error.find("overlap"), std::string::npos);
}

// --- validate_still_clip_invariants (Text/Image need still_duration) --------

TEST(StillClipInvariants, InjectedStillWithDurationOk) {
    // A Text/Image clip carrying a positive still_duration is valid.
    auto c = freeze_clip("t", 0, 2000, 0);  // still_duration = 2000
    c.injected_still = true;
    EXPECT_TRUE(validate_still_clip_invariants({c}).ok);
}

TEST(StillClipInvariants, InjectedStillWithoutDurationRejected) {
    // A Text/Image clip (no decodable source) with no still_duration would deref
    // a decoder it never opened — must be rejected up front.
    auto c = clip("t", 0, -1, 1.0, 0);  // no still_duration
    c.injected_still = true;
    auto r = validate_still_clip_invariants({c});
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.error.find("still_duration"), std::string::npos);
}

TEST(StillClipInvariants, InjectedStillWithZeroDurationRejected) {
    auto c = freeze_clip("t", 0, 0, 0);  // still_duration == 0 (not > 0)
    c.injected_still = true;
    EXPECT_FALSE(validate_still_clip_invariants({c}).ok);
}

TEST(StillClipInvariants, FreezeIsNotInjectedAndNeedsNoDuration) {
    // A Freeze re-decodes a real source; it is NOT injected, so the invariant
    // does not apply even though it carries a still_duration anyway.
    EXPECT_TRUE(validate_still_clip_invariants({freeze_clip("t", 0, 2000, 0)}).ok);
}

TEST(StillClipInvariants, PlainDecodedClipIsExempt) {
    // An ordinary decoded clip (injected_still == false) is never subject to it.
    EXPECT_TRUE(validate_still_clip_invariants({clip("t", 0, 1000, 1.0, 0)}).ok);
}

TEST(StillClipInvariants, EmptyIsOk) {
    EXPECT_TRUE(validate_still_clip_invariants({}).ok);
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

// --- Transitions (ADR-0029) -------------------------------------------------

TEST(TimelineTransitions, NoneIsOk) {
    EXPECT_TRUE(validate_timeline_transitions(
                    {clip("t", 0, 1000, 1.0, 0)}, {})
                    .ok);
}

TEST(TimelineTransitions, WindowWithinBothClipsOk) {
    // Two abutting 1000ns clips, a 400ns window straddling the boundary: each
    // half (200ns) fits inside its clip.
    EXPECT_TRUE(validate_timeline_transitions(
                    {clip("t", 0, 1000, 1.0, 0),
                     clip("t", 0, 1000, 1.0, 1000)},
                    {txn("t", 0, 400)})
                    .ok);
}

TEST(TimelineTransitions, OutOfRangeBoundaryRejected) {
    auto r = validate_timeline_transitions(
        {clip("t", 0, 1000, 1.0, 0),
         clip("t", 0, 1000, 1.0, 1000)},
        {txn("t", 1, 400)});  // boundary after the last clip
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.error.find("range"), std::string::npos);
}

TEST(TimelineTransitions, UnknownTrackRejected) {
    auto r = validate_timeline_transitions(
        {clip("t", 0, 1000, 1.0, 0),
         clip("t", 0, 1000, 1.0, 1000)},
        {txn("other", 0, 400)});
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.error.find("unknown track"), std::string::npos);
}

TEST(TimelineTransitions, GapBetweenClipsRejected) {
    auto r = validate_timeline_transitions(
        {clip("t", 0, 1000, 1.0, 0),
         clip("t", 0, 1000, 1.0, 1500)},  // 500ns gap after the first clip
        {txn("t", 0, 400)});
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.error.find("abut"), std::string::npos);
}

TEST(TimelineTransitions, ZeroDurationRejected) {
    auto r = validate_timeline_transitions(
        {clip("t", 0, 1000, 1.0, 0),
         clip("t", 0, 1000, 1.0, 1000)},
        {txn("t", 0, 0)});
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.error.find("positive"), std::string::npos);
}

TEST(TimelineTransitions, DurationExceedsTwiceShorterClipRejected) {
    // Shorter clip is 500ns, so the max window is 1000ns; 1200ns overruns.
    auto r = validate_timeline_transitions(
        {clip("t", 0, 1000, 1.0, 0),
         clip("t", 0, 500, 1.0, 1000)},
        {txn("t", 0, 1200)});
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.error.find("twice"), std::string::npos);
}

TEST(TimelineTransitions, DurationEqualsTwiceShorterClipOk) {
    EXPECT_TRUE(validate_timeline_transitions(
                    {clip("t", 0, 1000, 1.0, 0),
                     clip("t", 0, 500, 1.0, 1000)},
                    {txn("t", 0, 1000)})  // exactly 2*500
                    .ok);
}

TEST(TimelineTransitions, TwoTransitionsOnSameBoundaryRejected) {
    auto r = validate_timeline_transitions(
        {clip("t", 0, 1000, 1.0, 0),
         clip("t", 0, 1000, 1.0, 1000)},
        {txn("t", 0, 400), txn("t", 0, 200)});
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.error.find("same boundary"), std::string::npos);
}

TEST(TimelineTransitions, AdjacentTransitionsShareMiddleClipOk) {
    // Middle clip is 1000ns; it lends 200ns (head) + 200ns (tail) = 400ns < 1000.
    EXPECT_TRUE(validate_timeline_transitions(
                    {clip("t", 0, 1000, 1.0, 0),
                     clip("t", 0, 1000, 1.0, 1000),
                     clip("t", 0, 1000, 1.0, 2000)},
                    {txn("t", 0, 400), txn("t", 1, 400)})
                    .ok);
}

TEST(TimelineTransitions, AdjacentTransitionsOverrunSharedClipRejected) {
    // Middle clip is 600ns. Each window is 800ns (<=2*600 individually, ok),
    // but it must lend 400ns head + 400ns tail = 800ns > 600ns.
    auto r = validate_timeline_transitions(
        {clip("t", 0, 1000, 1.0, 0),
         clip("t", 0, 600, 1.0, 1000),
         clip("t", 0, 1000, 1.0, 1600)},
        {txn("t", 0, 800), txn("t", 1, 800)});
    EXPECT_FALSE(r.ok);
    EXPECT_NE(r.error.find("overrun"), std::string::npos);
}

TEST(TimelineTransitions, SpeedAwareDurationUsesTimelineLength) {
    // 2x speed: source 1000ns -> timeline 500ns. So clip[0] timeline length is
    // 500ns and ends at 500; clip[1] abuts at 500. Shorter clip = 500ns, max
    // window = 1000ns. A 1000ns window is exactly allowed; 1200ns is not.
    EXPECT_TRUE(validate_timeline_transitions(
                    {clip("t", 0, 1000, 2.0, 0),
                     clip("t", 0, 1000, 1.0, 500)},
                    {txn("t", 0, 1000)})
                    .ok);
    auto bad = validate_timeline_transitions(
        {clip("t", 0, 1000, 2.0, 0),
         clip("t", 0, 1000, 1.0, 500)},
        {txn("t", 0, 1200)});
    EXPECT_FALSE(bad.ok);
}
