#include "avf/core/segment_running_time.h"

#include <cmath>

namespace avf {

namespace {
constexpr double kRateEpsilon = 1e-6;
double effective_rate(double rate) noexcept {
    return std::abs(rate) < kRateEpsilon ? 1.0 : rate;
}
}  // namespace

ClockTime segment_running_time(const Segment& seg, ClockTime pts) noexcept {
    if (!pts.is_valid()) return kClockTimeNone;
    const ClockTime delta = seg.start.is_valid() ? (pts - seg.start) : pts;
    const ClockTime base  = seg.base.is_valid() ? seg.base : ClockTime(0);
    const double    rate  = effective_rate(seg.rate);
    if (std::abs(rate - 1.0) < kRateEpsilon) {
        return base + delta;
    }
    return base + ClockTime::from_seconds(delta.seconds() / rate);
}

ClockTime segment_position(const Segment& seg, ClockTime base_time,
                           ClockTime now) noexcept {
    if (!base_time.is_valid()) return kClockTimeNone;
    const ClockTime running   = now - base_time;
    const ClockTime seg_base  = seg.base.is_valid() ? seg.base : ClockTime(0);
    const ClockTime seg_start = seg.start.is_valid() ? seg.start : ClockTime(0);
    if (running < seg_base) return seg_start;
    const ClockTime running_in_seg = running - seg_base;
    const double    rate = effective_rate(seg.rate);
    if (std::abs(rate - 1.0) < kRateEpsilon) {
        return seg_start + running_in_seg;
    }
    return seg_start + ClockTime::from_seconds(running_in_seg.seconds() * rate);
}

}  // namespace avf
