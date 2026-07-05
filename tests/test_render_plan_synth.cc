#include "avf/core/render_plan_synth.h"

#include <gtest/gtest.h>

#include "avf/core/clock_time.h"
#include "avf/core/placed_clip_map.h"
#include "avf/core/project_resolution.h"

using namespace avf;

namespace {

constexpr int64_t kSec = 1'000'000'000LL;

ClockTime ns(int64_t v) { return ClockTime(v); }

// A clip placed at [start, start+dur) on the timeline at unity Speed (so the
// timeline extent equals the source trim). `source_in` is irrelevant to the
// synthesis gates; only the placement window matters for `contains`.
SynthClip clip_at(int64_t start_ns, int64_t dur_ns, float opacity = 1.0f) {
    SynthClip c;
    c.placed  = PlacedClipMap(ns(0), ns(dur_ns), /*speed=*/1.0, ns(start_ns));
    c.opacity = opacity;
    return c;
}

// A still clip (Freeze / Text Clip, ADR-0032/0036) placed at [start, start+dur)
// on the timeline. Its SOURCE-time is constant across the span, so its keyframe
// animation must be evaluated in clip-relative TIMELINE-time (ADR-0036).
SynthClip still_clip_at(int64_t start_ns, int64_t dur_ns, float opacity = 1.0f) {
    SynthClip c;
    c.placed    = PlacedClipMap::freeze(ns(0), ns(dur_ns), ns(start_ns));
    c.opacity   = opacity;
    c.is_still  = true;
    return c;
}

SynthTrack track(std::string id, std::vector<SynthClip> clips,
                 bool sample_black = false) {
    SynthTrack t;
    t.id           = std::move(id);
    t.clips        = std::move(clips);
    t.sample_black = sample_black;
    return t;
}

// Most tests have no Transitions; this wrapper keeps their calls terse.
RenderPlanPick synth(ClockTime t, const std::vector<SynthTrack>& tracks,
                     const std::vector<SynthSpan>& spans, int w, int h) {
    return synthesise_render_plan(t, tracks, spans, /*transitions=*/{}, w, h);
}

}  // namespace

TEST(RenderPlanSynth, KeptSingleTrackFullScreen) {
    std::vector<SynthTrack> tracks{track("A", {clip_at(0, 1 * kSec)})};
    auto p = synth(ns(kSec / 2), tracks, {}, 0, 0);

    EXPECT_EQ(p.out_w, kDefaultProjectWidth);
    EXPECT_EQ(p.out_h, kDefaultProjectHeight);
    ASSERT_EQ(p.tracks.size(), 1u);
    EXPECT_EQ(p.tracks[0].track_index, 0);
    EXPECT_EQ(p.tracks[0].clip_index, 0);
    EXPECT_FLOAT_EQ(p.tracks[0].opacity, 1.0f);
    EXPECT_EQ(p.tracks[0].track_fx_span, -1);
    EXPECT_TRUE(p.global_fx_spans.empty());
    ASSERT_EQ(p.gates.size(), 1u);
    EXPECT_EQ(p.gates[0], PlanGate::kKept);
}

TEST(RenderPlanSynth, OpacityCurveAnimatesPickOpacity) {
    // Clip on [0,4s) at unity Speed; fade Opacity 0->1 across its source span.
    SynthClip c = clip_at(0, 4 * kSec, /*opacity=*/1.0f);
    c.opacity_curve = PropertyCurve(
        {Keyframe{ns(0), 0.0f}, Keyframe{ns(4 * kSec), 1.0f}});
    std::vector<SynthTrack> tracks{track("A", {c})};

    EXPECT_NEAR(synth(ns(1 * kSec), tracks, {}, 0, 0).tracks[0].opacity,
                0.25f, 1e-4f);
    EXPECT_NEAR(synth(ns(3 * kSec), tracks, {}, 0, 0).tracks[0].opacity,
                0.75f, 1e-4f);
}

TEST(RenderPlanSynth, OpacityCurveZeroGatesTrackOff) {
    // Fade 0->1 over [0,4s): at grid 0 the animated Opacity is 0, so the track
    // drops through the zero-opacity gate exactly as a scalar opacity 0 would.
    SynthClip c = clip_at(0, 4 * kSec, /*opacity=*/1.0f);
    c.opacity_curve = PropertyCurve(
        {Keyframe{ns(0), 0.0f}, Keyframe{ns(4 * kSec), 1.0f}});
    std::vector<SynthTrack> tracks{track("A", {c})};

    auto p = synth(ns(0), tracks, {}, 0, 0);
    EXPECT_TRUE(p.tracks.empty());
    ASSERT_EQ(p.gates.size(), 1u);
    EXPECT_EQ(p.gates[0], PlanGate::kDroppedZeroOpacity);
}

TEST(RenderPlanSynth, TransformStaticFallbackOnPick) {
    // No transform curves: the pick carries the clip's static transform scalars.
    SynthClip c = clip_at(0, 4 * kSec);
    c.transform.scale        = 1.5f;
    c.transform.translate_x  = 0.2f;
    c.transform.rotation_deg = 30.0f;
    std::vector<SynthTrack> tracks{track("A", {c})};

    auto p = synth(ns(2 * kSec), tracks, {}, 0, 0);
    ASSERT_EQ(p.tracks.size(), 1u);
    EXPECT_FLOAT_EQ(p.tracks[0].transform.scale, 1.5f);
    EXPECT_FLOAT_EQ(p.tracks[0].transform.translate_x, 0.2f);
    EXPECT_FLOAT_EQ(p.tracks[0].transform.rotation_deg, 30.0f);
}

TEST(RenderPlanSynth, ScaleCurveAnimatesPickTransform) {
    // Scale ramps 1->2 across the source span; the pick's resolved transform
    // scale tracks it per frame, while un-animated channels keep their scalar.
    SynthClip c = clip_at(0, 4 * kSec);
    c.transform.translate_y = 0.1f;  // static channel, must survive
    c.scale_curve = PropertyCurve(
        {Keyframe{ns(0), 1.0f}, Keyframe{ns(4 * kSec), 2.0f}});
    std::vector<SynthTrack> tracks{track("A", {c})};

    auto p = synth(ns(1 * kSec), tracks, {}, 0, 0);
    ASSERT_EQ(p.tracks.size(), 1u);
    EXPECT_NEAR(p.tracks[0].transform.scale, 1.25f, 1e-4f);
    EXPECT_FLOAT_EQ(p.tracks[0].transform.translate_y, 0.1f);
}

TEST(RenderPlanSynth, StillClipOpacityCurveAnimatesOverTimelineSpan) {
    // A still clip (Freeze / Text) has a CONSTANT source-time, so evaluating its
    // Opacity Curve at source-time would freeze it on the first Keyframe. ADR-0036:
    // a still's curves are evaluated in clip-relative TIMELINE-time, so a fade
    // 0->1 across [0, dur) plays out as the playhead crosses the span. The clip
    // is placed at a NON-zero start so source-time != timeline-time.
    SynthClip c = still_clip_at(2 * kSec, 4 * kSec);  // [2s, 6s)
    c.opacity_curve = PropertyCurve(
        {Keyframe{ns(0), 0.0f}, Keyframe{ns(4 * kSec), 1.0f}});
    std::vector<SynthTrack> tracks{track("A", {c})};

    // 1s into the clip (grid 3s) -> 0.25; 3s in (grid 5s) -> 0.75.
    EXPECT_NEAR(synth(ns(3 * kSec), tracks, {}, 0, 0).tracks[0].opacity,
                0.25f, 1e-4f);
    EXPECT_NEAR(synth(ns(5 * kSec), tracks, {}, 0, 0).tracks[0].opacity,
                0.75f, 1e-4f);
}

TEST(RenderPlanSynth, StillClipScaleCurveAnimatesOverTimelineSpan) {
    // Same rule for the transform: a Text Clip's scale-pop / fly-in animates in
    // clip-relative timeline-time, not its constant source-time.
    SynthClip c = still_clip_at(2 * kSec, 4 * kSec);  // [2s, 6s)
    c.scale_curve = PropertyCurve(
        {Keyframe{ns(0), 1.0f}, Keyframe{ns(4 * kSec), 2.0f}});
    std::vector<SynthTrack> tracks{track("A", {c})};

    EXPECT_NEAR(synth(ns(3 * kSec), tracks, {}, 0, 0).tracks[0].transform.scale,
                1.25f, 1e-4f);
}

TEST(RenderPlanSynth, ExplicitProjectResolution) {
    auto p = synth(ns(0), {}, {}, 1920, 1080);
    EXPECT_EQ(p.out_w, 1920);
    EXPECT_EQ(p.out_h, 1080);
    EXPECT_TRUE(p.tracks.empty());
    EXPECT_TRUE(p.gates.empty());
}

TEST(RenderPlanSynth, BlackSampleDroppedEvenWithActiveClip) {
    std::vector<SynthTrack> tracks{
        track("A", {clip_at(0, 1 * kSec)}, /*sample_black=*/true)};
    auto p = synth(ns(kSec / 2), tracks, {}, 0, 0);
    EXPECT_TRUE(p.tracks.empty());
    ASSERT_EQ(p.gates.size(), 1u);
    EXPECT_EQ(p.gates[0], PlanGate::kDroppedBlack);
}

TEST(RenderPlanSynth, NoActiveClipInGap) {
    std::vector<SynthTrack> tracks{track("A", {clip_at(0, 1 * kSec)})};
    auto p = synth(ns(2 * kSec), tracks, {}, 0, 0);  // past end
    EXPECT_TRUE(p.tracks.empty());
    ASSERT_EQ(p.gates.size(), 1u);
    EXPECT_EQ(p.gates[0], PlanGate::kDroppedNoClip);
}

TEST(RenderPlanSynth, ZeroOpacityDropped) {
    std::vector<SynthTrack> tracks{
        track("A", {clip_at(0, 1 * kSec, /*opacity=*/0.0f)})};
    auto p = synth(ns(kSec / 2), tracks, {}, 0, 0);
    EXPECT_TRUE(p.tracks.empty());
    EXPECT_EQ(p.gates[0], PlanGate::kDroppedZeroOpacity);
}

TEST(RenderPlanSynth, NegativeOpacityClampsToZeroAndDrops) {
    std::vector<SynthTrack> tracks{
        track("A", {clip_at(0, 1 * kSec, /*opacity=*/-0.5f)})};
    auto p = synth(ns(kSec / 2), tracks, {}, 0, 0);
    EXPECT_TRUE(p.tracks.empty());
    EXPECT_EQ(p.gates[0], PlanGate::kDroppedZeroOpacity);
}

TEST(RenderPlanSynth, HighOpacityClampsToOneAndKeeps) {
    std::vector<SynthTrack> tracks{
        track("A", {clip_at(0, 1 * kSec, /*opacity=*/2.0f)})};
    auto p = synth(ns(kSec / 2), tracks, {}, 0, 0);
    ASSERT_EQ(p.tracks.size(), 1u);
    EXPECT_FLOAT_EQ(p.tracks[0].opacity, 1.0f);
}

// Gate order is observable: a black sample wins even when grid_t is also in a
// gap (no active clip).
TEST(RenderPlanSynth, BlackGateBeatsNoClipGate) {
    std::vector<SynthTrack> tracks{
        track("A", {clip_at(0, 1 * kSec)}, /*sample_black=*/true)};
    auto p = synth(ns(5 * kSec), tracks, {}, 0, 0);  // gap + black
    EXPECT_EQ(p.gates[0], PlanGate::kDroppedBlack);
}

TEST(RenderPlanSynth, MultiTrackKeepsInputOrder) {
    std::vector<SynthTrack> tracks{
        track("bottom", {clip_at(0, 2 * kSec)}),
        track("top", {clip_at(0, 2 * kSec)})};
    auto p = synth(ns(kSec), tracks, {}, 0, 0);
    ASSERT_EQ(p.tracks.size(), 2u);
    EXPECT_EQ(p.tracks[0].track_index, 0);
    EXPECT_EQ(p.tracks[1].track_index, 1);
}

// A dropped middle track does not shift the kept tracks' track_index.
TEST(RenderPlanSynth, DroppedTrackPreservesIndices) {
    std::vector<SynthTrack> tracks{
        track("a", {clip_at(0, 2 * kSec)}),
        track("b", {clip_at(0, 2 * kSec)}, /*sample_black=*/true),  // dropped
        track("c", {clip_at(0, 2 * kSec)})};
    auto p = synth(ns(kSec), tracks, {}, 0, 0);
    ASSERT_EQ(p.tracks.size(), 2u);
    EXPECT_EQ(p.tracks[0].track_index, 0);
    EXPECT_EQ(p.tracks[1].track_index, 2);
    EXPECT_EQ(p.gates[1], PlanGate::kDroppedBlack);
}

TEST(RenderPlanSynth, SecondClipBecomesActive) {
    std::vector<SynthTrack> tracks{
        track("A", {clip_at(0, 1 * kSec), clip_at(1 * kSec, 1 * kSec)})};
    auto p = synth(ns(kSec + kSec / 2), tracks, {}, 0, 0);
    ASSERT_EQ(p.tracks.size(), 1u);
    EXPECT_EQ(p.tracks[0].clip_index, 1);
}

TEST(RenderPlanSynth, TrackScopedSpanMatchesOnlyItsTrack) {
    std::vector<SynthTrack> tracks{
        track("A", {clip_at(0, 2 * kSec)}),
        track("B", {clip_at(0, 2 * kSec)})};
    std::vector<SynthSpan> spans{SynthSpan{ns(0), ns(2 * kSec), "A"}};
    auto p = synth(ns(kSec), tracks, spans, 0, 0);
    ASSERT_EQ(p.tracks.size(), 2u);
    EXPECT_EQ(p.tracks[0].track_fx_span, 0);   // track A
    EXPECT_EQ(p.tracks[1].track_fx_span, -1);  // track B
    EXPECT_TRUE(p.global_fx_spans.empty());
}

TEST(RenderPlanSynth, GlobalSpanMatchesEmptyTarget) {
    std::vector<SynthTrack> tracks{track("A", {clip_at(0, 2 * kSec)})};
    std::vector<SynthSpan> spans{SynthSpan{ns(0), ns(2 * kSec), ""}};
    auto p = synth(ns(kSec), tracks, spans, 0, 0);
    EXPECT_EQ(p.global_fx_spans, (std::vector<int>{0}));
    EXPECT_EQ(p.tracks[0].track_fx_span, -1);
}

TEST(RenderPlanSynth, SpanIsHalfOpen) {
    std::vector<SynthTrack> tracks{track("A", {clip_at(0, 4 * kSec)})};
    std::vector<SynthSpan> spans{SynthSpan{ns(kSec), ns(2 * kSec), ""}};

    // start is inclusive.
    EXPECT_EQ(synth(ns(kSec), tracks, spans, 0, 0).global_fx_spans,
              (std::vector<int>{0}));
    // end is exclusive.
    EXPECT_TRUE(synth(ns(2 * kSec), tracks, spans, 0, 0).global_fx_spans.empty());
    // just before end matches.
    EXPECT_EQ(synth(ns(2 * kSec - 1), tracks, spans, 0, 0).global_fx_spans,
              (std::vector<int>{0}));
}

// ADR-0046: multiple active global spans STACK (declaration order = z-order),
// where the legacy model kept only the first match. The executor chains them.
TEST(RenderPlanSynth, GlobalSpansStackInDeclarationOrder) {
    std::vector<SynthTrack> tracks{track("A", {clip_at(0, 4 * kSec)})};
    std::vector<SynthSpan> spans{
        SynthSpan{ns(0), ns(4 * kSec), ""},
        SynthSpan{ns(0), ns(4 * kSec), ""}};
    auto p = synth(ns(kSec), tracks, spans, 0, 0);
    EXPECT_EQ(p.global_fx_spans, (std::vector<int>{0, 1}));
}

// Only the spans active at grid_t contribute, still in declaration order.
TEST(RenderPlanSynth, GlobalSpansStackOnlyActive) {
    std::vector<SynthTrack> tracks{track("A", {clip_at(0, 4 * kSec)})};
    std::vector<SynthSpan> spans{
        SynthSpan{ns(0), ns(4 * kSec), ""},          // active at 1s
        SynthSpan{ns(2 * kSec), ns(4 * kSec), ""},   // not active at 1s
        SynthSpan{ns(0), ns(2 * kSec), ""}};         // active at 1s
    auto p = synth(ns(kSec), tracks, spans, 0, 0);
    EXPECT_EQ(p.global_fx_spans, (std::vector<int>{0, 2}));
}

TEST(RenderPlanSynth, EmptyTimeline) {
    auto p = synth(ns(0), {}, {}, 0, 0);
    EXPECT_TRUE(p.tracks.empty());
    EXPECT_TRUE(p.gates.empty());
    EXPECT_TRUE(p.global_fx_spans.empty());
    EXPECT_EQ(p.out_w, kDefaultProjectWidth);
}

// ---- Transitions (ADR-0029) ------------------------------------------------

namespace {

// Two abutting 4s clips on track A; boundary at T0 = 4s. A 2s Dissolve straddles
// it (window [3s, 5s]).
std::vector<SynthTrack> two_clip_track() {
    return {track("A", {clip_at(0, 4 * kSec), clip_at(4 * kSec, 4 * kSec)})};
}
SynthTransition dissolve_after0(int64_t dur_ns) {
    SynthTransition x;
    x.track_index      = 0;
    x.after_clip_index = 0;
    x.duration         = ns(dur_ns);
    return x;
}

}  // namespace

TEST(RenderPlanSynth, NoTransitionWhenWindowNotEntered) {
    auto tracks = two_clip_track();
    std::vector<SynthTransition> txns{dissolve_after0(2 * kSec)};  // window [3,5]
    auto p = synthesise_render_plan(ns(kSec), tracks, {}, txns, 0, 0);  // t=1s
    ASSERT_EQ(p.tracks.size(), 1u);
    EXPECT_EQ(p.tracks[0].clip_index, 0);
    EXPECT_EQ(p.tracks[0].transition_index, -1);
    EXPECT_EQ(p.tracks[0].partner_clip_index, -1);
}

TEST(RenderPlanSynth, LeadInHalfOutgoingLiveIncomingFrozenFirst) {
    auto tracks = two_clip_track();
    std::vector<SynthTransition> txns{dissolve_after0(2 * kSec)};  // window [3,5], T0=4
    auto p = synthesise_render_plan(ns(3 * kSec + kSec / 2), tracks, {}, txns, 0, 0);  // t=3.5s < T0
    ASSERT_EQ(p.tracks.size(), 1u);
    const auto& tp = p.tracks[0];
    EXPECT_EQ(tp.clip_index, 0);                       // outgoing is LIVE
    EXPECT_EQ(tp.transition_index, 0);                 // the only authored transition
    EXPECT_EQ(tp.partner_clip_index, 1);               // incoming is frozen
    EXPECT_EQ(tp.partner_freeze, FreezeEdge::kFirstFrame);
    EXPECT_FLOAT_EQ(tp.transition_progress, 0.25f);    // (3.5-3)/2
}

TEST(RenderPlanSynth, LagHalfIncomingLiveOutgoingFrozenLast) {
    auto tracks = two_clip_track();
    std::vector<SynthTransition> txns{dissolve_after0(2 * kSec)};  // window [3,5], T0=4
    auto p = synthesise_render_plan(ns(4 * kSec + kSec / 2), tracks, {}, txns, 0, 0);  // t=4.5s >= T0
    ASSERT_EQ(p.tracks.size(), 1u);
    const auto& tp = p.tracks[0];
    EXPECT_EQ(tp.clip_index, 1);                       // incoming is LIVE
    EXPECT_EQ(tp.partner_clip_index, 0);               // outgoing is frozen
    EXPECT_EQ(tp.partner_freeze, FreezeEdge::kLastFrame);
    EXPECT_FLOAT_EQ(tp.transition_progress, 0.75f);    // (4.5-3)/2
}

TEST(RenderPlanSynth, ProgressIsZeroAtWindowStartHalfAtBoundary) {
    auto tracks = two_clip_track();
    std::vector<SynthTransition> txns{dissolve_after0(2 * kSec)};  // window [3,5], T0=4
    EXPECT_FLOAT_EQ(synthesise_render_plan(ns(3 * kSec), tracks, {}, txns, 0, 0)
                        .tracks[0].transition_progress, 0.0f);
    EXPECT_FLOAT_EQ(synthesise_render_plan(ns(4 * kSec), tracks, {}, txns, 0, 0)
                        .tracks[0].transition_progress, 0.5f);
}

// Exactly at the boundary T0 the lag half owns the frame (incoming live).
TEST(RenderPlanSynth, BoundaryBelongsToLagHalf) {
    auto tracks = two_clip_track();
    std::vector<SynthTransition> txns{dissolve_after0(2 * kSec)};
    auto p = synthesise_render_plan(ns(4 * kSec), tracks, {}, txns, 0, 0);  // t == T0
    ASSERT_EQ(p.tracks.size(), 1u);
    EXPECT_EQ(p.tracks[0].clip_index, 1);
    EXPECT_EQ(p.tracks[0].partner_freeze, FreezeEdge::kLastFrame);
}

// A black LIVE sample still drops the whole track during a transition (the gate
// keys off the live sample, ADR-0029).
TEST(RenderPlanSynth, BlackLiveSampleDropsTrackInTransition) {
    auto tracks = two_clip_track();
    tracks[0].sample_black = true;
    std::vector<SynthTransition> txns{dissolve_after0(2 * kSec)};
    auto p = synthesise_render_plan(ns(3 * kSec + kSec / 2), tracks, {}, txns, 0, 0);
    EXPECT_TRUE(p.tracks.empty());
    EXPECT_EQ(p.gates[0], PlanGate::kDroppedBlack);
}

// A transition referencing the last clip (no incoming) is ignored.
TEST(RenderPlanSynth, TransitionPastLastClipIgnored) {
    auto tracks = two_clip_track();
    SynthTransition x = dissolve_after0(2 * kSec);
    x.after_clip_index = 1;  // clip 1 has no successor
    auto p = synthesise_render_plan(ns(4 * kSec + kSec / 2), tracks, {}, {x}, 0, 0);
    ASSERT_EQ(p.tracks.size(), 1u);
    EXPECT_EQ(p.tracks[0].transition_index, -1);
}

// transition_index is the position of the responsible transition in the input,
// so the Adapter can resolve THIS transition's name + params (ADR-0030) — not a
// constant. Three abutting clips → boundaries at 4s and 8s; a transition on each.
TEST(RenderPlanSynth, TransitionIndexIdentifiesWhichTransition) {
    std::vector<SynthTrack> tracks{
        track("A", {clip_at(0, 4 * kSec), clip_at(4 * kSec, 4 * kSec),
                    clip_at(8 * kSec, 4 * kSec)})};
    SynthTransition first = dissolve_after0(2 * kSec);  // window [3,5]
    SynthTransition second;
    second.track_index      = 0;
    second.after_clip_index = 1;                        // window [7,9], T0=8
    second.duration         = ns(2 * kSec);
    std::vector<SynthTransition> txns{first, second};

    EXPECT_EQ(synthesise_render_plan(ns(3 * kSec + kSec / 2), tracks, {}, txns, 0, 0)
                  .tracks[0].transition_index, 0);      // first window
    EXPECT_EQ(synthesise_render_plan(ns(7 * kSec + kSec / 2), tracks, {}, txns, 0, 0)
                  .tracks[0].transition_index, 1);      // second window
}

TEST(RenderPlanSynth, PartnerOpacityClamped) {
    std::vector<SynthTrack> tracks{
        track("A", {clip_at(0, 4 * kSec, /*opacity=*/0.5f),
                    clip_at(4 * kSec, 4 * kSec, /*opacity=*/2.0f)})};
    std::vector<SynthTransition> txns{dissolve_after0(2 * kSec)};
    auto p = synthesise_render_plan(ns(3 * kSec + kSec / 2), tracks, {}, txns, 0, 0);
    ASSERT_EQ(p.tracks.size(), 1u);
    EXPECT_FLOAT_EQ(p.tracks[0].opacity, 0.5f);          // live (outgoing)
    EXPECT_FLOAT_EQ(p.tracks[0].partner_opacity, 1.0f);  // incoming 2.0 clamped
}

// --- Frame-quantised clip activation (ADR-0016) ----------------------------
// A clip placed at a raw, sub-frame playhead (e.g. a Text Clip added while
// paused) must be active from the grid frame its start falls in, so the
// floor-snapped paused landing shows it immediately rather than one frame late.

TEST(RenderPlanSynth, FrameSnapActivatesStillClipPlacedMidFrame) {
    // A Text/Freeze still placed at 1.5s — mid-frame on a 1s grid — for 3s.
    std::vector<SynthTrack> tracks{track("T", {still_clip_at(3 * kSec / 2, 3 * kSec)})};

    // No quantisation: grid 1s precedes the raw 1.5s start, so nothing is active
    // — exactly the "text doesn't show until the next tick" symptom.
    EXPECT_EQ(synthesise_render_plan(ns(kSec), tracks, {}, {}, 0, 0, /*fdur=*/0)
                  .gates[0],
              PlanGate::kDroppedNoClip);

    // Quantised to the 1s grid: the start floors to frame 1 (1s), so the clip is
    // active at grid 1s.
    auto p = synthesise_render_plan(ns(kSec), tracks, {}, {}, 0, 0, /*fdur=*/kSec);
    ASSERT_EQ(p.tracks.size(), 1u);
    EXPECT_EQ(p.gates[0], PlanGate::kKept);
    EXPECT_EQ(p.tracks[0].clip_index, 0);
}

TEST(RenderPlanSynth, FrameSnapActivatesDecodedClipPlacedMidFrame) {
    std::vector<SynthTrack> tracks{track("A", {clip_at(3 * kSec / 2, 3 * kSec)})};
    EXPECT_EQ(synthesise_render_plan(ns(kSec), tracks, {}, {}, 0, 0, /*fdur=*/0)
                  .gates[0],
              PlanGate::kDroppedNoClip);
    EXPECT_EQ(synthesise_render_plan(ns(kSec), tracks, {}, {}, 0, 0, /*fdur=*/kSec)
                  .gates[0],
              PlanGate::kKept);
}

TEST(RenderPlanSynth, FrameSnapLeavesEndAndPastEndUnchanged) {
    // [1.5s, 4.5s): quantisation moves only the START. A grid past the END stays
    // dropped, so a clip never lingers a frame beyond its end.
    std::vector<SynthTrack> tracks{track("A", {clip_at(3 * kSec / 2, 3 * kSec)})};
    EXPECT_EQ(synthesise_render_plan(ns(5 * kSec), tracks, {}, {}, 0, 0, /*fdur=*/kSec)
                  .gates[0],
              PlanGate::kDroppedNoClip);
}

// ADR-0046 + ADR-0016: a global Effect Segment dropped at a raw, sub-frame
// playhead must be active at the committed paused landing (playhead floored to
// the grid), not only after the playhead is nudged forward — the "选中特效界面没
//显示特效，往前移一点才有" symptom. Mirrors the clip frame-snap.
TEST(RenderPlanSynth, FrameSnapActivatesGlobalSpanDroppedMidFrame) {
    std::vector<SynthTrack> tracks{track("A", {clip_at(0, 6 * kSec)})};
    std::vector<SynthSpan> spans{SynthSpan{ns(3 * kSec / 2), ns(9 * kSec / 2), ""}};  // [1.5s,4.5s)

    // No quantisation: grid 1s precedes the raw 1.5s start → span not active.
    EXPECT_TRUE(synthesise_render_plan(ns(kSec), tracks, spans, {}, 0, 0, /*fdur=*/0)
                    .global_fx_spans.empty());
    // Quantised to the 1s grid: the start floors to frame 1 (1s) → active at 1s.
    EXPECT_EQ(synthesise_render_plan(ns(kSec), tracks, spans, {}, 0, 0, /*fdur=*/kSec)
                  .global_fx_spans,
              (std::vector<int>{0}));
    // The END is NOT snapped: a grid past 4.5s stays inactive.
    EXPECT_TRUE(synthesise_render_plan(ns(5 * kSec), tracks, spans, {}, 0, 0, /*fdur=*/kSec)
                    .global_fx_spans.empty());
}

TEST(RenderPlanSynth, FrameSnapKeepsFirstMatchAtContiguousCut) {
    // Abutting A[0,4s) | B[4s,8s) with a frame-aligned cut. Quantisation must not
    // flip the boundary frame's owner: first-match still returns the outgoing A
    // at its last frame, B from the next.
    std::vector<SynthTrack> tracks{
        track("A", {clip_at(0, 4 * kSec), clip_at(4 * kSec, 4 * kSec)})};
    // Last grid strictly inside A.
    EXPECT_EQ(synthesise_render_plan(ns(4 * kSec - kSec), tracks, {}, {}, 0, 0, kSec)
                  .tracks[0].clip_index,
              0);
    // At the cut grid (== B's start) B owns the frame.
    EXPECT_EQ(synthesise_render_plan(ns(4 * kSec), tracks, {}, {}, 0, 0, kSec)
                  .tracks[0].clip_index,
              1);
}
