#include "avf/core/reverse_trim_mirror.h"

#include <gtest/gtest.h>

using namespace avf;

namespace {
constexpr ClockTime kSec(int64_t s) { return ClockTime(s * 1'000'000'000LL); }
}  // namespace

// ADR-0031: a reversed clip plays a reversed rendition R (same duration D as the
// original) FORWARD. Source-time t in the original lives at (D - t) in R, so the
// trim [source_in, source_out) mirrors to [D - source_out, D - source_in).

TEST(ReverseTrimMirror, WholeSourceStaysWhole) {
    // in=0, out="to end" (none) over a 10s source -> the whole reversed file.
    const auto r = mirror_reversed_trim(kSec(0), kClockTimeNone, kSec(10));
    EXPECT_EQ(r.source_in, kSec(0));
    EXPECT_EQ(r.source_out, kSec(10));
}

TEST(ReverseTrimMirror, MiddleTrimMirrorsAroundDuration) {
    // [2s, 5s) over 10s -> [10-5, 10-2) = [5s, 8s).
    const auto r = mirror_reversed_trim(kSec(2), kSec(5), kSec(10));
    EXPECT_EQ(r.source_in, kSec(5));
    EXPECT_EQ(r.source_out, kSec(8));
}

TEST(ReverseTrimMirror, HeadTrimBecomesTailTrim) {
    // [0, 4s) over 10s -> [6s, 10s).
    const auto r = mirror_reversed_trim(kSec(0), kSec(4), kSec(10));
    EXPECT_EQ(r.source_in, kSec(6));
    EXPECT_EQ(r.source_out, kSec(10));
}

TEST(ReverseTrimMirror, TailTrimWithOpenOutBecomesHeadTrim) {
    // [6s, end) over 10s -> [0, 4s).
    const auto r = mirror_reversed_trim(kSec(6), kClockTimeNone, kSec(10));
    EXPECT_EQ(r.source_in, kSec(0));
    EXPECT_EQ(r.source_out, kSec(4));
}

TEST(ReverseTrimMirror, ClampsTrimOutsideDuration) {
    // out past D is treated as D; in below 0 is treated as 0.
    const auto r = mirror_reversed_trim(ClockTime(-5), kSec(12), kSec(10));
    EXPECT_EQ(r.source_in, kSec(0));   // 10 - 10 (clamped out)
    EXPECT_EQ(r.source_out, kSec(10));  // 10 - 0 (clamped in)
}

TEST(ReverseTrimMirror, InvalidDurationYieldsOpenWholeTrim) {
    // Without a known duration the mirror is undefined; fall back to the whole
    // reversed file [0, end) so prepare() can still proceed (it has D itself).
    const auto r = mirror_reversed_trim(kSec(2), kSec(5), kClockTimeNone);
    EXPECT_EQ(r.source_in, kSec(0));
    EXPECT_EQ(r.source_out, kClockTimeNone);
}

// --- Keyframe mirroring (ADR-0033) -----------------------------------------

TEST(ReverseKeyframeMirror, ScalarMirrorsAroundDuration) {
    EXPECT_EQ(mirror_keyframe_source_time(kSec(2), kSec(10)), kSec(8));
    EXPECT_EQ(mirror_keyframe_source_time(kSec(0), kSec(10)), kSec(10));
    EXPECT_EQ(mirror_keyframe_source_time(kSec(10), kSec(10)), kSec(0));
}

TEST(ReverseKeyframeMirror, OutOfWindowKeyMirrorsExactlyNotClamped) {
    // ADR-0033 #7: Reverse mirrors but does not alter the curve. A Keyframe
    // authored outside [0, D] must mirror by the exact affine D - s (so it lands
    // out-of-window too), NOT snap onto a boundary where it would become a
    // phantom anchor inside the reversed window.
    EXPECT_EQ(mirror_keyframe_source_time(kSec(12), kSec(10)), kSec(-2));
    EXPECT_EQ(mirror_keyframe_source_time(kSec(-3), kSec(10)), kSec(13));
    // Invalid D leaves the time unchanged (mirror undefined).
    EXPECT_EQ(mirror_keyframe_source_time(kSec(2), kClockTimeNone), kSec(2));
}

TEST(ReverseKeyframeMirror, MirrorIsExactAcrossTheWindow) {
    // value_R(D - t) == value_forward(t) for every t — the property clamping
    // used to break. Keys span beyond the eventual trim; check the identity at
    // several t over a 10s source.
    PropertyCurve fwd({Keyframe{kSec(1), 0.2f}, Keyframe{kSec(7), 0.9f}});
    PropertyCurve rev = mirror_property_curve(fwd, kSec(10));
    for (int64_t t = 0; t <= 10; ++t) {
        EXPECT_NEAR(rev.value_at(kSec(10 - t)), fwd.value_at(kSec(t)), 1e-5f)
            << "t=" << t;
    }
}

TEST(ReverseKeyframeMirror, CurveFadeInBecomesTimelineFadeOut) {
    // A fade-in 0->1 over content [1s, 5s] on a 10s source. Reversed, the same
    // content runs backwards, so the animation mirrors to keys 5s=1.0, 9s=0.0.
    PropertyCurve in({Keyframe{kSec(1), 0.0f}, Keyframe{kSec(5), 1.0f}});
    PropertyCurve out = mirror_property_curve(in, kSec(10));

    EXPECT_FALSE(out.empty());
    EXPECT_NEAR(out.value_at(kSec(5)), 1.0f, 1e-5f);  // mirrored peak
    EXPECT_NEAR(out.value_at(kSec(9)), 0.0f, 1e-5f);  // mirrored trough
    EXPECT_NEAR(out.value_at(kSec(7)), 0.5f, 1e-5f);  // midpoint of the segment
    EXPECT_NEAR(out.value_at(kSec(2)), 1.0f, 1e-5f);  // clamped before first key
}

TEST(ReverseKeyframeMirror, EmptyCurveStaysEmpty) {
    EXPECT_TRUE(mirror_property_curve(PropertyCurve{}, kSec(10)).empty());
}
