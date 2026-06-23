// PropertyCurve — a Clip property expressed as a function of source-time
// (ADR-0033). A list of Keyframes (source-time -> value) plus a per-segment
// interpolation rule, evaluated to one float at any source-time. The value
// analogue of the Speed Curve (ADR-0017): where ClipTimeMap *defines* the
// time map, a PropertyCurve is *driven by* it — its value is read at the
// already-mapped source-time. Zero/one Keyframe is the degenerate constant
// case, so a clip with no Keyframes behaves exactly as its old scalar field.
//
// Backs animated Opacity / Gain now, and Layout transform / Effect parameters
// later — each scalar channel is one PropertyCurve (a vecN property is N of
// them). Keyframes are anchored to source-time so they stick to source content
// under trim, Speed and Reverse for free (CONTEXT: Property Curve, Keyframe).
//
// Pure value type: no platform deps, trivially host-testable. Times are
// nanoseconds via ClockTime; `value_at` takes ABSOLUTE source-time.
#pragma once

#include <cstdint>
#include <vector>

#include "avf/core/clock_time.h"

namespace avf {

// How a segment between two Keyframes is interpolated. Only Linear is honoured
// today; the field is carried per-Keyframe so ease/bezier can be added later as
// pure data without changing this interface (ADR-0033).
enum class Interp : std::uint8_t {
    Linear = 0,
};

// One anchor of a PropertyCurve: the property takes `value` at absolute
// source-time `source_time`. `interp` selects how the segment STARTING at this
// Keyframe (toward the next) is interpolated.
struct Keyframe {
    ClockTime source_time{0};
    float     value = 0.0f;
    Interp    interp = Interp::Linear;
};

class PropertyCurve {
public:
    // Empty curve: no Keyframes. `empty()` is true and the caller falls back to
    // the clip's scalar field. `value_at` on an empty curve returns 0.
    PropertyCurve() = default;

    // Build from Keyframes. They are sorted by source_time on construction, so
    // callers may pass them in any order.
    explicit PropertyCurve(std::vector<Keyframe> keys);

    // Evaluate at absolute source-time. One Keyframe is a constant; before the
    // first / after the last Keyframe the value is held (clamped); between two
    // it follows the left Keyframe's interpolation rule (Linear today).
    [[nodiscard]] float value_at(ClockTime source) const noexcept;

    [[nodiscard]] bool empty() const noexcept { return keys_.empty(); }

    // The Keyframes, sorted by source_time. Exposed read-only for transforms that
    // rebuild a curve (e.g. Reverse mirrors each Keyframe's source-time, ADR-0033).
    [[nodiscard]] const std::vector<Keyframe>& keys() const noexcept { return keys_; }

private:
    std::vector<Keyframe> keys_;
};

}  // namespace avf
