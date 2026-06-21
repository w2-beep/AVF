#include "avf/core/playback_clock.h"

#include <gtest/gtest.h>

#include <cstdint>

using namespace avf;

constexpr int64_t kFrame = 33'333'333;  // ~30fps
constexpr int64_t kLate  = 300'000'000;
constexpr int64_t kCap   = 200'000'000;

// --- snap_to_grid ----------------------------------------------------------

TEST(SnapToGrid, NonPositiveSnapsToZero) {
    EXPECT_EQ(snap_to_grid(0, kFrame), 0);
    EXPECT_EQ(snap_to_grid(-5, kFrame), 0);
}

TEST(SnapToGrid, FloorsToMultiple) {
    EXPECT_EQ(snap_to_grid(kFrame + 10, kFrame), kFrame);
    EXPECT_EQ(snap_to_grid(2 * kFrame - 1, kFrame), kFrame);
}

TEST(SnapToGrid, UnknownFrameDurIsNoop) {
    EXPECT_EQ(snap_to_grid(12345, 0), 12345);
}

// --- advance_tick ----------------------------------------------------------

TEST(AdvanceTick, NormalAdvanceNoDrop) {
    auto r = advance_tick(kFrame, kFrame, /*master*/ kFrame, kLate);
    EXPECT_EQ(r.tick_ns, 2 * kFrame);
    EXPECT_FALSE(r.dropped);
}

TEST(AdvanceTick, NegativeMasterNeverDrops) {
    auto r = advance_tick(0, kFrame, /*master*/ -1, kLate);
    EXPECT_EQ(r.tick_ns, kFrame);
    EXPECT_FALSE(r.dropped);
}

TEST(AdvanceTick, FarBehindMasterCatchesUpOnGrid) {
    // tick at ~0, master at 10s -> beyond 300ms -> snap to grid near 10s.
    const int64_t master = 10'000'000'000LL;
    auto r = advance_tick(0, kFrame, master, kLate);
    EXPECT_TRUE(r.dropped);
    EXPECT_EQ(r.tick_ns, (master / kFrame) * kFrame);
    EXPECT_LE(r.tick_ns, master);
}

TEST(AdvanceTick, WithinThresholdDoesNotDrop) {
    // new tick = kFrame; master only 100ms ahead -> no drop.
    auto r = advance_tick(0, kFrame, kFrame + 100'000'000, kLate);
    EXPECT_FALSE(r.dropped);
    EXPECT_EQ(r.tick_ns, kFrame);
}

// --- warmup_gate -----------------------------------------------------------

TEST(WarmupGate, NotAudioMasterDisarms) {
    auto g = warmup_gate(/*audio_master*/ false, -1, 1000, 5000, kCap);
    EXPECT_EQ(g.deadline_ns, -1);
    EXPECT_FALSE(g.hold);
}

TEST(WarmupGate, MasterAnchoredDisarms) {
    auto g = warmup_gate(true, /*master*/ 0, 1000, 5000, kCap);
    EXPECT_EQ(g.deadline_ns, -1);
    EXPECT_FALSE(g.hold);
}

TEST(WarmupGate, ArmsOnFirstStallAndHolds) {
    const int64_t mono = 1'000'000'000LL;
    auto g = warmup_gate(true, /*master*/ -1, mono, /*cur_deadline*/ -1, kCap);
    EXPECT_EQ(g.deadline_ns, mono + kCap);
    EXPECT_TRUE(g.hold);
}

TEST(WarmupGate, KeepsArmedDeadlineAndReleasesAfterCap) {
    const int64_t deadline = 1'000'000'000LL + kCap;
    // mono already past the armed deadline -> release.
    auto g = warmup_gate(true, -1, deadline + 1, deadline, kCap);
    EXPECT_EQ(g.deadline_ns, deadline);  // unchanged
    EXPECT_FALSE(g.hold);
}

// --- playback_at_eos -------------------------------------------------------

TEST(PlaybackAtEos, RequiresAllEosDurationAndReached) {
    EXPECT_TRUE(playback_at_eos(true, 5000, 5000));
    EXPECT_TRUE(playback_at_eos(true, 6000, 5000));
    EXPECT_FALSE(playback_at_eos(false, 6000, 5000));   // not all eos
    EXPECT_FALSE(playback_at_eos(true, 4000, 5000));    // not reached
    EXPECT_FALSE(playback_at_eos(true, 6000, 0));       // unknown duration
}

// --- forward_resume_ready --------------------------------------------------

namespace {
constexpr int64_t kMs  = 1'000'000LL;       // 1ms in ns
constexpr int64_t kTol = 100 * kMs;         // 100ms warm tolerance
}  // namespace

TEST(ForwardResumeReady, NotPrimedNeverReady) {
    // Decoder not parked forward-primed: resume always needs a warm.
    EXPECT_FALSE(forward_resume_ready(/*primed*/ false, 2000 * kMs, 2600 * kMs,
                                      2100 * kMs, kTol));
}

TEST(ForwardResumeReady, EmptyRingNotReady) {
    EXPECT_FALSE(forward_resume_ready(true, INT64_MIN, INT64_MIN, 2100 * kMs, kTol));
}

TEST(ForwardResumeReady, PausedOvershootCoveredByRing) {
    // The reported bug: paused at 2133ms, preread carried the frontier to 2635ms
    // (~0.5s ahead). A frontier-only check rejects (diff 502ms > 100ms tol), but
    // the pause point is still buffered in the ring [2133, 2635] -> ready.
    EXPECT_TRUE(forward_resume_ready(true, /*ring_min*/ 2133 * kMs,
                                     /*ring_max*/ 2635 * kMs,
                                     /*resume*/ 2133 * kMs, kTol));
}

TEST(ForwardResumeReady, FreshlyWarmedSingleFrame) {
    // Just warmed: ring collapses to ~one frame at the resume point.
    EXPECT_TRUE(forward_resume_ready(true, 2100 * kMs, 2102 * kMs, 2133 * kMs, kTol));
}

TEST(ForwardResumeReady, BackwardSeekRingNoLongerCovers) {
    // Backward seek to 2.1s while the ring still holds the old [7.2, 7.7] run:
    // the resume point is far below ring_min -> not ready, caller must warm.
    EXPECT_FALSE(forward_resume_ready(true, 7200 * kMs, 7700 * kMs, 2100 * kMs, kTol));
}

TEST(ForwardResumeReady, ResumeAheadOfRingNotReady) {
    // Resume point past the decoded frontier (beyond tolerance) -> would walk a
    // hole; not ready.
    EXPECT_FALSE(forward_resume_ready(true, 2000 * kMs, 2200 * kMs, 3000 * kMs, kTol));
}

TEST(ForwardResumeReady, ToleranceAtRingEdges) {
    // Within tolerance just below ring_min and just above ring_max is accepted.
    EXPECT_TRUE(forward_resume_ready(true, 2000 * kMs, 2600 * kMs,
                                     2000 * kMs - 50 * kMs, kTol));
    EXPECT_TRUE(forward_resume_ready(true, 2000 * kMs, 2600 * kMs,
                                     2600 * kMs + 50 * kMs, kTol));
    EXPECT_FALSE(forward_resume_ready(true, 2000 * kMs, 2600 * kMs,
                                      2600 * kMs + 150 * kMs, kTol));
}
