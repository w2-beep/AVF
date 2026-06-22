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
