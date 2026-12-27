#include "avf/core/placed_clip_map.h"

namespace avf {

namespace {

// An unresolved source_out ("to end of source", single-clip case before a
// decoder resolves it) collapses to a zero-length placement so timeline_end ==
// timeline_start, matching the prior Compositor/extent behaviour. The real map
// is built once the track resolves source_out and reconstructs this value.
ClipTimeMap build_map(ClockTime source_in, ClockTime source_out,
                      std::vector<SpeedPoint> curve) {
    if (!source_out.is_valid()) return ClipTimeMap(source_in, source_in, std::move(curve));
    return ClipTimeMap(source_in, source_out, std::move(curve));
}

}  // namespace

PlacedClipMap::PlacedClipMap(ClockTime source_in, ClockTime source_out,
                             double speed, ClockTime timeline_start,
                             ClockTime timeline_duration)
    : map_(build_map(source_in, source_out,
                     std::vector<SpeedPoint>{{0.0, speed}, {1.0, speed}})),
      tl_start_(timeline_start),
      tl_duration_(timeline_duration) {}

PlacedClipMap::PlacedClipMap(ClockTime source_in, ClockTime source_out,
                             std::vector<SpeedPoint> curve, ClockTime timeline_start,
                             ClockTime timeline_duration)
    : map_(build_map(source_in, source_out, std::move(curve))),
      tl_start_(timeline_start),
      tl_duration_(timeline_duration) {}

PlacedClipMap PlacedClipMap::freeze(ClockTime source_at, ClockTime freeze_duration,
                                    ClockTime timeline_start) {
    PlacedClipMap p;
    p.map_      = ClipTimeMap::freeze(source_at, freeze_duration);
    p.tl_start_ = timeline_start;
    return p;
}

ClockTime PlacedClipMap::duration() const noexcept {
    if (tl_duration_.is_valid() && tl_duration_.nanoseconds() > 0) {
        return tl_duration_;
    }
    return map_.timeline_duration();
}

ClockTime PlacedClipMap::timeline_end() const noexcept {
    return tl_start_ + duration();
}

bool PlacedClipMap::contains(ClockTime t) const noexcept {
    return t >= tl_start_ && t < timeline_end();
}

ClockTime PlacedClipMap::source_at_timeline(ClockTime t) const noexcept {
    return map_.source_at(t - tl_start_);
}

ClockTime PlacedClipMap::timeline_of_source(ClockTime source) const noexcept {
    return tl_start_ + map_.timeline_at(source);
}

double PlacedClipMap::speed_at_timeline(ClockTime t) const noexcept {
    return map_.speed_at(t - tl_start_);
}

}  // namespace avf
