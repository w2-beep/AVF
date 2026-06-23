#include "avf/core/property_curve.h"

#include <algorithm>

namespace avf {

PropertyCurve::PropertyCurve(std::vector<Keyframe> keys) : keys_(std::move(keys)) {
    std::stable_sort(keys_.begin(), keys_.end(),
                     [](const Keyframe& a, const Keyframe& b) {
                         return a.source_time.nanoseconds() < b.source_time.nanoseconds();
                     });
}

float PropertyCurve::value_at(ClockTime source) const noexcept {
    if (keys_.empty()) return 0.0f;

    const int64_t t = source.nanoseconds();
    // Held (clamped) outside the Keyframe span — also covers the single-Keyframe
    // constant case, where front() == back().
    if (t <= keys_.front().source_time.nanoseconds()) return keys_.front().value;
    if (t >= keys_.back().source_time.nanoseconds())  return keys_.back().value;

    // Interpolate within the bracketing segment. The LEFT Keyframe's interp rule
    // governs the segment; only Linear is honoured today (ADR-0033).
    for (std::size_t i = 1; i < keys_.size(); ++i) {
        const int64_t t1 = keys_[i].source_time.nanoseconds();
        if (t <= t1) {
            const int64_t t0 = keys_[i - 1].source_time.nanoseconds();
            if (t1 == t0) return keys_[i].value;  // coincident anchors
            const float  v0   = keys_[i - 1].value;
            const float  v1   = keys_[i].value;
            const double frac = static_cast<double>(t - t0) /
                                static_cast<double>(t1 - t0);
            return static_cast<float>(v0 + (v1 - v0) * frac);
        }
    }
    return keys_.back().value;  // unreachable (t < back() handled above)
}

}  // namespace avf
