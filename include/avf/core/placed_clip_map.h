// PlacedClipMap — a clip's ClipTimeMap together with its placement on the
// timeline (ADR-0017). The single source of truth for everything
// timeline-ABSOLUTE about one placed clip: its derived timeline_end and both
// directions of the absolute timeline-time <-> source-time remap.
//
// ClipTimeMap is placement-agnostic: it maps clip-RELATIVE timeline-time
// ([0, timeline_duration]) to/from ABSOLUTE source-time. Every consumer that
// places the clip on the timeline must additionally fold in `timeline_start`
// (the +/- offset). Before this type that offset, plus the
// `timeline_end = timeline_start + timeline_duration()` derivation, was
// re-implemented in VideoTrack, AudioTrack, the Compositor and editor::prepare
// — four chances to drift. PlacedClipMap concentrates it: build the map once,
// add the offset once, and hand callers one absolute-time interface.
//
// Pure value type: no platform deps, trivially testable on host. All times are
// nanoseconds via ClockTime. An unresolved source_out (kClockTimeNone, the
// single-clip "to end of source" case before a decoder resolves it) yields a
// zero-length placement (timeline_end == timeline_start), matching the prior
// Compositor behaviour; rebuild the PlacedClipMap once source_out is known.
#pragma once

#include <vector>

#include "avf/core/clip_time_map.h"
#include "avf/core/clock_time.h"

namespace avf {

class PlacedClipMap {
public:
    // Identity placeholder: zero-length clip placed at the origin.
    PlacedClipMap() = default;

    // Uniform Speed (M1): a constant Speed Curve over [source_in, source_out),
    // placed at `timeline_start`. An invalid source_out yields a zero-length
    // placement (see header).
    PlacedClipMap(ClockTime source_in, ClockTime source_out, double speed,
                  ClockTime timeline_start,
                  ClockTime timeline_duration = kClockTimeNone);

    // General Speed Curve (M2): see ClipTimeMap's curve constructor.
    PlacedClipMap(ClockTime source_in, ClockTime source_out,
                  std::vector<SpeedPoint> curve, ClockTime timeline_start,
                  ClockTime timeline_duration = kClockTimeNone);

    // Freeze form (ADR-0032): a Freeze holding `source_at` still for
    // an explicit `freeze_duration`, placed at `timeline_start`. The duration is
    // stored, not derived; source_at_timeline is constant across the placed span.
    static PlacedClipMap freeze(ClockTime source_at, ClockTime freeze_duration,
                                ClockTime timeline_start);

    // The clip's start on the timeline (absolute timeline-time).
    [[nodiscard]] ClockTime timeline_start() const noexcept { return tl_start_; }

    // Derived end on the timeline: timeline_start + the clip's timeline
    // duration under its Speed. Equals timeline_start for an unresolved clip.
    [[nodiscard]] ClockTime timeline_end() const noexcept;

    // The clip's timeline duration (integral of 1/Speed over the trimmed source).
    [[nodiscard]] ClockTime duration() const noexcept;

    // True iff `t` (absolute timeline-time) falls in [timeline_start, timeline_end).
    [[nodiscard]] bool contains(ClockTime t) const noexcept;

    // absolute timeline-time -> absolute source-time (clamped to the trim).
    [[nodiscard]] ClockTime source_at_timeline(ClockTime t) const noexcept;

    // absolute source-time -> absolute timeline-time.
    [[nodiscard]] ClockTime timeline_of_source(ClockTime source) const noexcept;

    // Local Speed (source consumed per unit timeline-time) at an absolute
    // timeline-time — the per-block audio stretch ratio.
    [[nodiscard]] double speed_at_timeline(ClockTime t) const noexcept;

    // The placement-agnostic map, exposed for callers that genuinely work in
    // clip-relative / source coordinates (e.g. handing it to the Scrub Cache).
    [[nodiscard]] const ClipTimeMap& map() const noexcept { return map_; }
    [[nodiscard]] ClockTime source_in()  const noexcept { return map_.source_in(); }
    [[nodiscard]] ClockTime source_out() const noexcept { return map_.source_out(); }

private:
    ClipTimeMap map_;
    ClockTime   tl_start_{0};
    ClockTime   tl_duration_{kClockTimeNone};
};

}  // namespace avf
