// Scenario sweep — the executable half of docs/scenarios.md.
//
// play / seek / step all sample the SAME synthesise_render_plan at some grid
// time (the play-vs-seek-vs-step difference lives in preview_sample_policy, not
// here). So the strongest synthesis-layer anti-regression net is to sweep the
// playhead across the WHOLE timeline and assert the cross-cutting invariants at
// EVERY position — turning "did I break some prior scenario?" into red/green.
//
// The headline assertion is the anti-ripple property: adding a Transition must
// not change which clip is live or whether a track is kept at any position. A
// new feature proves it is ADDITIVE over the existing scenarios by leaving this
// sweep green, instead of the author re-checking each scenario by hand.
#include "avf/core/render_plan_synth.h"

#include <gtest/gtest.h>

#include <cstdlib>

#include "avf/core/clock_time.h"
#include "avf/core/placed_clip_map.h"
#include "avf/core/project_resolution.h"

using namespace avf;

namespace {

constexpr int64_t kSec = 1'000'000'000LL;

ClockTime ns(int64_t v) { return ClockTime(v); }

SynthClip clip_at(int64_t start_ns, int64_t dur_ns, float opacity = 1.0f) {
    SynthClip c;
    c.placed  = PlacedClipMap(ns(0), ns(dur_ns), /*speed=*/1.0, ns(start_ns));
    c.opacity = opacity;
    return c;
}

SynthTrack track(std::string id, std::vector<SynthClip> clips) {
    SynthTrack t;
    t.id    = std::move(id);
    t.clips = std::move(clips);
    return t;
}

// Two abutting 4s clips on track A; boundary T0 = 4s. A 2s Dissolve straddles it
// (window [3s, 5s]). This is the canonical "transition over a cut" timeline.
std::vector<SynthTrack> two_clip_track() {
    return {track("A", {clip_at(0, 4 * kSec), clip_at(4 * kSec, 4 * kSec)})};
}

SynthTransition dissolve_after0(int64_t dur_ns) {
    SynthTransition x;
    x.track_index      = 0;
    x.after_clip_index = 0;
    x.duration         = ns(dur_ns);
    x.kind             = TransitionKind::kDissolve;
    return x;
}

// Universal invariants that must hold for ANY pick, at ANY playhead position,
// regardless of which features are active. Adding a feature must not violate
// these for the existing timeline.
void ExpectStructurallyValid(const RenderPlanPick& p, std::size_t n_tracks) {
    EXPECT_GT(p.out_w, 0);
    EXPECT_GT(p.out_h, 0);
    ASSERT_EQ(p.gates.size(), n_tracks);

    int prev_index = -1;
    for (const auto& tp : p.tracks) {
        // Kept tracks come back in input (z-order) order, never reordered.
        EXPECT_GT(tp.track_index, prev_index);
        prev_index = tp.track_index;
        EXPECT_GE(tp.track_index, 0);
        EXPECT_LT(tp.track_index, static_cast<int>(n_tracks));

        // A kept track always has positive, clamped opacity (zero-opacity tracks
        // are gated out, never returned).
        EXPECT_GT(tp.opacity, 0.0f);
        EXPECT_LE(tp.opacity, 1.0f);

        // Transition fields are self-consistent either way.
        if (tp.transition_kind == TransitionKind::kNone) {
            EXPECT_EQ(tp.partner_clip_index, -1);
            EXPECT_EQ(tp.partner_freeze, FreezeEdge::kNone);
        } else {
            EXPECT_GE(tp.partner_clip_index, 0);
            EXPECT_NE(tp.partner_freeze, FreezeEdge::kNone);
            EXPECT_GE(tp.transition_progress, 0.0f);
            EXPECT_LE(tp.transition_progress, 1.0f);
            EXPECT_GE(tp.partner_opacity, 0.0f);
            EXPECT_LE(tp.partner_opacity, 1.0f);
            // The frozen partner is the immediate neighbour of the live clip.
            EXPECT_EQ(std::abs(tp.partner_clip_index - tp.clip_index), 1);
        }
    }
}

}  // namespace

// One parameter = one playhead position (ns), swept across the whole timeline.
class ScenarioSweep : public ::testing::TestWithParam<int64_t> {};

// Invariants hold at every position, with the Transition active.
TEST_P(ScenarioSweep, InvariantsHoldWithTransition) {
    const auto tracks = two_clip_track();
    const std::vector<SynthTransition> txns{dissolve_after0(2 * kSec)};
    const auto p =
        synthesise_render_plan(ns(GetParam()), tracks, {}, txns, 0, 0);
    ExpectStructurallyValid(p, tracks.size());
}

// THE anti-ripple property (no-ripple / total-duration-unchanged, ADR-0029):
// at every position, adding the Transition leaves the kept-set, the gate
// reasons, the LIVE clip and the live opacity exactly as they were without it.
// The transition is purely additive (it only attaches a frozen partner +
// progress); it never disturbs which frame a prior scenario would have shown.
TEST_P(ScenarioSweep, TransitionIsAdditiveOverPriorBehaviour) {
    const auto tracks = two_clip_track();
    const auto without = synthesise_render_plan(ns(GetParam()), tracks, {},
                                                 /*transitions=*/{}, 0, 0);
    const auto with = synthesise_render_plan(ns(GetParam()), tracks, {},
                                             {dissolve_after0(2 * kSec)}, 0, 0);

    EXPECT_EQ(with.out_w, without.out_w);
    EXPECT_EQ(with.out_h, without.out_h);
    EXPECT_EQ(with.gates, without.gates);  // same keep/drop decisions
    ASSERT_EQ(with.tracks.size(), without.tracks.size());
    for (std::size_t i = 0; i < with.tracks.size(); ++i) {
        EXPECT_EQ(with.tracks[i].track_index, without.tracks[i].track_index);
        EXPECT_EQ(with.tracks[i].clip_index, without.tracks[i].clip_index);
        EXPECT_FLOAT_EQ(with.tracks[i].opacity, without.tracks[i].opacity);
    }
}

// 81 positions, every 100ms across [0s, 8s] — covers both clips, the gap-free
// boundary, the whole transition window and the tails.
INSTANTIATE_TEST_SUITE_P(EveryTenthSecond, ScenarioSweep,
                         ::testing::Range<int64_t>(0, 8 * kSec + 1, kSec / 10));

// Progress rises monotonically 0 → 1 as the playhead crosses the window, so a
// seek/step landing anywhere inside is continuous with playback (no jump).
TEST(ScenarioMatrix, TransitionProgressMonotonicAcrossWindow) {
    const auto tracks = two_clip_track();
    const std::vector<SynthTransition> txns{dissolve_after0(2 * kSec)};

    float last = -1.0f;
    int   samples_in_window = 0;
    // Window is [3s, 5s]; sweep [2.5s, 5.5s] at 50ms steps, a bit beyond each side.
    for (int64_t t = 2 * kSec + kSec / 2; t <= 5 * kSec + kSec / 2; t += kSec / 20) {
        const auto p = synthesise_render_plan(ns(t), tracks, {}, txns, 0, 0);
        ASSERT_EQ(p.tracks.size(), 1u);
        if (p.tracks[0].transition_kind == TransitionKind::kNone) continue;
        ++samples_in_window;
        EXPECT_GE(p.tracks[0].transition_progress, last);
        last = p.tracks[0].transition_progress;
    }
    EXPECT_GT(samples_in_window, 0);
    EXPECT_LE(last, 1.0f);
}

// ---- plan_prewarm_targets (ADR-0029): which frozen frames to snapshot --------
// This is the decision lifted out of the (host-untested) Android executor, so
// the "what to prewarm" choice is now verifiable here rather than only on device.

namespace {
SynthTransition txn(int track_index, int after_clip_index) {
    SynthTransition x;
    x.track_index      = track_index;
    x.after_clip_index = after_clip_index;
    x.duration         = ns(2 * kSec);
    x.kind             = TransitionKind::kDissolve;
    return x;
}
}  // namespace

// One transition → exactly two targets: incoming-first then outgoing-last.
TEST(PrewarmTargets, OneTransitionYieldsIncomingFirstThenOutgoingLast) {
    const auto targets =
        plan_prewarm_targets({txn(0, 0)}, /*clip_counts=*/{2});
    ASSERT_EQ(targets.size(), 2u);
    EXPECT_EQ(targets[0].track_index, 0);
    EXPECT_EQ(targets[0].clip_index, 1);   // incoming
    EXPECT_TRUE(targets[0].first);          // its FIRST frame
    EXPECT_EQ(targets[1].clip_index, 0);   // outgoing
    EXPECT_FALSE(targets[1].first);         // its LAST frame
}

// A transition on the last clip (no successor) snapshots nothing.
TEST(PrewarmTargets, TransitionWithoutSuccessorYieldsNothing) {
    EXPECT_TRUE(plan_prewarm_targets({txn(0, 1)}, {2}).empty());
}

// Out-of-range / negative track or clip indices are skipped, never crash.
TEST(PrewarmTargets, OutOfRangeIndicesSkipped) {
    EXPECT_TRUE(plan_prewarm_targets({txn(5, 0)}, {2}).empty());   // bad track
    EXPECT_TRUE(plan_prewarm_targets({txn(-1, 0)}, {2}).empty());  // bad track
    EXPECT_TRUE(plan_prewarm_targets({txn(0, -1)}, {2}).empty());  // bad clip
}

// Targets are de-duplicated across transitions that share an edge frame.
TEST(PrewarmTargets, SharedEdgeDeduplicated) {
    // On a 3-clip track: txn after 0 wants clip1-first + clip0-last; txn after 1
    // wants clip2-first + clip1-last. clip1 appears as first AND last (distinct
    // edges, both kept), but nothing is listed twice.
    const auto targets = plan_prewarm_targets({txn(0, 0), txn(0, 1)}, {3});
    ASSERT_EQ(targets.size(), 4u);
    for (std::size_t i = 0; i < targets.size(); ++i) {
        for (std::size_t j = i + 1; j < targets.size(); ++j) {
            const bool same = targets[i].track_index == targets[j].track_index &&
                              targets[i].clip_index == targets[j].clip_index &&
                              targets[i].first == targets[j].first;
            EXPECT_FALSE(same) << "duplicate target at " << i << "," << j;
        }
    }
}

// Empty transitions → empty plan (the common case; prewarm does nothing).
TEST(PrewarmTargets, NoTransitionsNoTargets) {
    EXPECT_TRUE(plan_prewarm_targets({}, {2, 3}).empty());
}
