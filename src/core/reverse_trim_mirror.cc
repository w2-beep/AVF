#include "avf/core/reverse_trim_mirror.h"

#include <algorithm>

namespace avf {

ReversedTrim mirror_reversed_trim(ClockTime source_in, ClockTime source_out,
                                  ClockTime source_duration) noexcept {
    // Undefined without a known duration: defer to the whole reversed file. The
    // caller (prepare) holds D itself and will resolve the open out from it.
    if (!source_duration.is_valid() || source_duration.nanoseconds() <= 0) {
        return {ClockTime(0), kClockTimeNone};
    }
    const int64_t d = source_duration.nanoseconds();

    // Clamp the original trim into [0, D]. An invalid/open out means "to end".
    const int64_t in = std::clamp<int64_t>(
        source_in.is_valid() ? source_in.nanoseconds() : 0, 0, d);
    const int64_t out = source_out.is_valid()
                            ? std::clamp<int64_t>(source_out.nanoseconds(), 0, d)
                            : d;

    return {ClockTime(d - out), ClockTime(d - in)};
}

ClockTime mirror_keyframe_source_time(ClockTime s,
                                      ClockTime source_duration) noexcept {
    if (!source_duration.is_valid() || source_duration.nanoseconds() <= 0) {
        return s;
    }
    const int64_t d = source_duration.nanoseconds();
    // Mirror WITHOUT clamping (unlike the trim, which must stay within the
    // media). value_R(D - t) == value_forward(t) holds for all t only if every
    // Keyframe maps by the exact affine s → D - s; clamping an out-of-[0,D]
    // Keyframe onto a boundary breaks that symmetry and pulls a phantom anchor
    // into the reversed window. Out-of-range times mirror to out-of-range times
    // (negative or > D) and stay inert, matching forward (ADR-0033 #7: Reverse
    // mirrors the curve, it does not alter it).
    const int64_t v = s.is_valid() ? s.nanoseconds() : 0;
    return ClockTime(d - v);
}

PropertyCurve mirror_property_curve(const PropertyCurve& curve,
                                    ClockTime source_duration) {
    std::vector<Keyframe> mirrored;
    mirrored.reserve(curve.keys().size());
    for (const Keyframe& k : curve.keys()) {
        Keyframe m = k;
        m.source_time = mirror_keyframe_source_time(k.source_time, source_duration);
        mirrored.push_back(m);
    }
    return PropertyCurve(std::move(mirrored));  // ctor re-sorts by source_time
}

}  // namespace avf
