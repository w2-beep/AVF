#include <gtest/gtest.h>

#include <cstdint>

#include "avf/core/audio_pll.h"

using avf::audio_pll_correct;
using avf::audio_pll_in_grace;
using avf::audio_pll_origin_ns;
using avf::AudioPllParams;

namespace {
constexpr int64_t MS = 1'000'000LL;
constexpr int64_t S  = 1'000'000'000LL;
constexpr AudioPllParams kP{80 * MS, 250'000};  // 80ms hard resync, 250us slew
}  // namespace

// ---- origin ---------------------------------------------------------------

TEST(AudioPll, OriginSubtractsElapsed) {
    // anchor: sys=10s, pos=48000 frames @ 48k -> 1s elapsed -> origin 9s.
    EXPECT_EQ(audio_pll_origin_ns(10 * S, 48000, 48000), 9 * S);
}

TEST(AudioPll, OriginRateZeroIsDegenerate) {
    EXPECT_EQ(audio_pll_origin_ns(10 * S, 48000, 0), 10 * S);
}

// ---- grace window ---------------------------------------------------------

TEST(AudioPll, GraceActiveWithinWindow) {
    // rebase at 1000ns, now 1000+5ms, grace 20ms -> in grace.
    EXPECT_TRUE(audio_pll_in_grace(1000, 1000 + 5 * MS, 20 * MS));
}

TEST(AudioPll, GraceExpiredOutsideWindow) {
    EXPECT_FALSE(audio_pll_in_grace(1000, 1000 + 25 * MS, 20 * MS));
}

TEST(AudioPll, GraceInactiveWhenNoRebase) {
    EXPECT_FALSE(audio_pll_in_grace(0, 5 * MS, 20 * MS));
}

// ---- correction -----------------------------------------------------------

TEST(AudioPll, NoDriftStaysPut) {
    // expected = origin + offset = 100s; cur = 100s -> no change.
    auto c = audio_pll_correct(100 * S, 90 * S, 10 * S, kP);
    EXPECT_EQ(c.new_base_ns, 100 * S);
    EXPECT_FALSE(c.hard_resync);
}

TEST(AudioPll, SmallPositiveDriftSlewsDownBounded) {
    // cur 100s, expected 100s-10ms -> drift +10ms (inside 80ms band, above the
    // 250us slew) -> nudge down by exactly one slew step.
    auto c = audio_pll_correct(100 * S, 100 * S - 10 * MS, 0, kP);
    EXPECT_EQ(c.new_base_ns, 100 * S - 250'000);
    EXPECT_FALSE(c.hard_resync);
}

TEST(AudioPll, SmallNegativeDriftSlewsUpBounded) {
    // cur 100s, expected 100s+10ms -> drift -10ms -> nudge up one slew step.
    auto c = audio_pll_correct(100 * S, 100 * S + 10 * MS, 0, kP);
    EXPECT_EQ(c.new_base_ns, 100 * S + 250'000);
    EXPECT_FALSE(c.hard_resync);
}

TEST(AudioPll, TinyDriftFullyCorrectedWithinSlew) {
    // drift +100us (< 250us slew) -> fully removed in one step.
    auto c = audio_pll_correct(100 * S + 100'000, 100 * S - 10 * S + 10 * S, 0, kP);
    // expected = origin(90s) + 0... rebuild cleanly:
    // cur = 100s + 100us, expected = 100s, drift +100us -> new = 100s.
    (void)c;
    auto c2 = audio_pll_correct(100 * S + 100'000, 100 * S, 0, kP);
    EXPECT_EQ(c2.new_base_ns, 100 * S);
    EXPECT_FALSE(c2.hard_resync);
}

TEST(AudioPll, LargeDriftHardResyncSnaps) {
    // drift +200ms > 80ms band -> snap straight to expected.
    auto c = audio_pll_correct(100 * S + 200 * MS, 100 * S, 0, kP);
    EXPECT_EQ(c.new_base_ns, 100 * S);
    EXPECT_TRUE(c.hard_resync);
}

TEST(AudioPll, LargeNegativeDriftHardResyncSnaps) {
    auto c = audio_pll_correct(100 * S - 200 * MS, 100 * S, 0, kP);
    EXPECT_EQ(c.new_base_ns, 100 * S);
    EXPECT_TRUE(c.hard_resync);
}
