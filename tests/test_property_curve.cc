#include <gtest/gtest.h>

#include "avf/core/property_curve.h"

using avf::ClockTime;
using avf::Interp;
using avf::Keyframe;
using avf::PropertyCurve;

namespace {

constexpr int64_t kSec = 1'000'000'000LL;
constexpr float   kTol = 1e-5f;

}  // namespace

// A single Keyframe is a constant: the property holds that value everywhere on
// the source axis, regardless of where it is sampled.
TEST(PropertyCurve, SingleKeyframeIsConstant) {
    PropertyCurve c({Keyframe{ClockTime(2 * kSec), 0.5f, Interp::Linear}});

    EXPECT_NEAR(c.value_at(ClockTime(0)), 0.5f, kTol);
    EXPECT_NEAR(c.value_at(ClockTime(2 * kSec)), 0.5f, kTol);
    EXPECT_NEAR(c.value_at(ClockTime(9 * kSec)), 0.5f, kTol);
}

// Between two Keyframes the value follows a straight line; the midpoint is the
// average. A fade 0->1 over [1s, 5s] is 0.5 at 3s.
TEST(PropertyCurve, LinearInterpolationBetweenTwoKeyframes) {
    PropertyCurve c({Keyframe{ClockTime(1 * kSec), 0.0f},
                     Keyframe{ClockTime(5 * kSec), 1.0f}});

    EXPECT_NEAR(c.value_at(ClockTime(3 * kSec)), 0.5f, kTol);   // midpoint
    EXPECT_NEAR(c.value_at(ClockTime(2 * kSec)), 0.25f, kTol);  // quarter
    EXPECT_NEAR(c.value_at(ClockTime(4 * kSec)), 0.75f, kTol);  // three-quarter
}

// Before the first / after the last Keyframe the value is held (clamped) to the
// boundary Keyframe's value, never extrapolated past it.
TEST(PropertyCurve, ClampsOutsideTheKeyframeSpan) {
    PropertyCurve c({Keyframe{ClockTime(1 * kSec), 0.2f},
                     Keyframe{ClockTime(5 * kSec), 0.8f}});

    EXPECT_NEAR(c.value_at(ClockTime(0)), 0.2f, kTol);          // before first
    EXPECT_NEAR(c.value_at(ClockTime(1 * kSec)), 0.2f, kTol);   // on first
    EXPECT_NEAR(c.value_at(ClockTime(5 * kSec)), 0.8f, kTol);   // on last
    EXPECT_NEAR(c.value_at(ClockTime(20 * kSec)), 0.8f, kTol);  // after last
}

// With three+ Keyframes each query lands in the correct bracketing segment, and
// the constructor sorts unordered input so the bracketing still holds.
TEST(PropertyCurve, MultiSegmentPicksCorrectBracketAndSortsInput) {
    // Passed out of order on purpose: 0->1 over [0,2s], then 1->0 over [2s,6s].
    PropertyCurve c({Keyframe{ClockTime(6 * kSec), 0.0f},
                     Keyframe{ClockTime(0), 0.0f},
                     Keyframe{ClockTime(2 * kSec), 1.0f}});

    EXPECT_NEAR(c.value_at(ClockTime(1 * kSec)), 0.5f, kTol);  // up-ramp midpoint
    EXPECT_NEAR(c.value_at(ClockTime(2 * kSec)), 1.0f, kTol);  // the peak
    EXPECT_NEAR(c.value_at(ClockTime(4 * kSec)), 0.5f, kTol);  // down-ramp midpoint
}

// An empty curve reports empty() so the caller can fall back to the scalar field.
TEST(PropertyCurve, EmptyCurveIsEmpty) {
    PropertyCurve c;
    EXPECT_TRUE(c.empty());

    PropertyCurve d({Keyframe{ClockTime(0), 1.0f}});
    EXPECT_FALSE(d.empty());
}
