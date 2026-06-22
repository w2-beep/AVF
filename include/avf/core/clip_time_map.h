// ClipTimeMap — per-clip source-time <-> timeline-time mapping under a Speed
// Curve (ADR-0017). The single source of truth for a clip's derived timeline
// duration and for both directions of the time remap; consumed by editor extent
// validation, VideoTrack (frame selection), AudioTrack (source span + per-block
// stretch ratio) and, later, the Scrub Cache.
//
// A clip's Speed is modelled as a function of *source-time* (normalised source
// position in [0,1]); the clip's timeline duration is the integral of 1/Speed
// over the trimmed source span. Uniform Speed is the degenerate constant Speed
// Curve and runs the exact same machinery — there is no separate linear path.
//
// Pure value type: no platform deps, trivially testable on host. Times are
// nanoseconds via ClockTime. `source_at`/`speed_at` take timeline-time RELATIVE
// to the clip start ([0, timeline_duration]); `source_at`/`timeline_at` exchange
// ABSOLUTE source-time ([source_in, source_out]).
#pragma once

#include <cstdint>
#include <vector>

#include "avf/core/clock_time.h"

namespace avf {

// One control point of a Speed Curve: the Speed multiplier at a normalised
// source position `pos` in [0,1] across the clip's trimmed source span.
struct SpeedPoint {
    double pos;    // normalised source position [0,1]
    double speed;  // speed multiplier at this position (> 0)
};

class ClipTimeMap {
public:
    // Authoring Speed range (CapCut curve range). Enforced by the authoring
    // layer (ClipDescriptor), NOT here — ClipTimeMap maps whatever Speed it is
    // given faithfully (it only guards against non-positive Speed to stay
    // well-defined), so video frame selection and audio stretch never diverge.
    static constexpr double kMinSpeed = 0.1;
    static constexpr double kMaxSpeed = 10.0;

    // Identity placeholder: zero-length clip at the origin.
    ClipTimeMap() = default;

    // Uniform Speed (M1): a constant Speed Curve over [source_in, source_out).
    ClipTimeMap(ClockTime source_in, ClockTime source_out, double speed);

    // General Speed Curve (M2): `curve` points sorted by `pos` over [0,1]. An
    // empty curve means Speed 1.0; a single point means that constant Speed.
    ClipTimeMap(ClockTime source_in, ClockTime source_out,
                std::vector<SpeedPoint> curve);

    // Freeze form (ADR-0032): hold a single source instant `source_at` still for
    // an explicit `timeline_duration`. The one map whose timeline duration is
    // stored, not derived (its source span is zero): source_at(·) is constant and
    // speed_at(·) is 0. Backs a Freeze clip.
    static ClipTimeMap freeze(ClockTime source_at, ClockTime timeline_duration);

    // Derived timeline length of the clip (integral of 1/Speed over the source).
    [[nodiscard]] ClockTime timeline_duration() const noexcept;

    // timeline-time (relative, [0, timeline_duration]) -> absolute source-time.
    [[nodiscard]] ClockTime source_at(ClockTime timeline) const noexcept;

    // absolute source-time ([source_in, source_out]) -> timeline-time (relative).
    [[nodiscard]] ClockTime timeline_at(ClockTime source) const noexcept;

    // Local Speed (source consumed per unit timeline-time) at a timeline-time —
    // the slope of the map, used as the per-block stretch ratio for audio.
    [[nodiscard]] double speed_at(ClockTime timeline) const noexcept;

    [[nodiscard]] ClockTime source_in()  const noexcept { return ClockTime(src_in_ns_); }
    [[nodiscard]] ClockTime source_out() const noexcept { return ClockTime(src_out_ns_); }

private:
    void build(std::vector<SpeedPoint> curve);

    int64_t src_in_ns_  = 0;
    int64_t src_out_ns_ = 0;
    // Monotonic cumulative table: grid node i maps src_ns_[i] <-> tl_ns_[i].
    // src_ns_ runs source_in..source_out; tl_ns_ runs 0..timeline_duration.
    std::vector<int64_t> src_ns_{0};
    std::vector<int64_t> tl_ns_{0};
};

}  // namespace avf
