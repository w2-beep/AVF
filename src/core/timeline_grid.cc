#include "avf/core/timeline_grid.h"

#include <algorithm>
#include <cstdlib>

namespace avf {

TimelineGrid::TimelineGrid(int64_t frame_dur_ns) noexcept
    : frame_dur_ns_(frame_dur_ns > 0 ? frame_dur_ns : 0) {}

TimelineFrame TimelineGrid::floor(ClockTime t) const noexcept {
  const int64_t ns = std::max<int64_t>(0, t.nanoseconds());
  if (frame_dur_ns_ <= 0) return TimelineFrame{ns};
  const int64_t tol = std::min<int64_t>(kToleranceNs, frame_dur_ns_ - 1);
  return TimelineFrame{(ns + tol) / frame_dur_ns_};
}

TimelineFrame TimelineGrid::ceil(ClockTime t) const noexcept {
  const int64_t ns = std::max<int64_t>(0, t.nanoseconds());
  if (frame_dur_ns_ <= 0) return TimelineFrame{ns};
  if (ns <= 0) return TimelineFrame{0};
  const int64_t tol = std::min<int64_t>(kToleranceNs, frame_dur_ns_ - 1);
  return TimelineFrame{std::max<int64_t>(1, (ns - tol + frame_dur_ns_ - 1) / frame_dur_ns_)};
}

ClockTime TimelineGrid::time(TimelineFrame f) const noexcept {
  const int64_t index = std::max<int64_t>(0, f.index);
  if (frame_dur_ns_ <= 0) return ClockTime(index);
  return ClockTime(index * frame_dur_ns_);
}

int64_t TimelineGrid::duration_frames(ClockTime duration) const noexcept {
  if (frame_dur_ns_ <= 0 || !duration.is_valid() ||
      duration.nanoseconds() <= 0) {
    return 0;
  }
  const int64_t tol = std::min<int64_t>(kToleranceNs, frame_dur_ns_ - 1);
  const int64_t frames = (duration.nanoseconds() + tol) / frame_dur_ns_;
  return std::max<int64_t>(1, frames);
}

ClockTime TimelineGrid::quantize_duration(ClockTime duration) const noexcept {
  const int64_t frames = duration_frames(duration);
  if (frames <= 0) return ClockTime(0);
  return ClockTime(frames * frame_dur_ns_);
}

TimelineSpan TimelineGrid::span_for(ClockTime start,
                                    ClockTime duration) const noexcept {
  const TimelineFrame begin = floor(start);
  return TimelineSpan{begin, TimelineFrame{begin.index + duration_frames(duration)}};
}

TimelineSpan TimelineGrid::normalize_span(ClockTime start,
                                          ClockTime end) const noexcept {
  const TimelineFrame begin = floor(start);
  if (!end.is_valid() || end <= start) return TimelineSpan{begin, begin};
  return TimelineSpan{begin, TimelineFrame{begin.index +
                                           duration_frames(end - start)}};
}

std::vector<TimelineLayout> normalize_track_layout(
    const std::vector<TimelineLayoutInput>& clips, const TimelineGrid& grid) {
  std::vector<TimelineLayout> out;
  out.reserve(clips.size());

  int64_t prev_raw_end_ns  = 0;
  int64_t prev_norm_end_ns = 0;
  bool    has_prev         = false;
  bool    prev_has_duration = false;

  for (const auto& c : clips) {
    const int64_t raw_start = std::max<int64_t>(0, c.requested_start_ns);
    const int64_t natural   =
        c.natural_duration_ns > 0 ? c.natural_duration_ns : 0;

    int64_t start_ns = grid.time(grid.floor(ClockTime(raw_start))).nanoseconds();
    if (has_prev) {
      if (natural > 0 && prev_has_duration &&
          std::abs(raw_start - prev_raw_end_ns) <= TimelineGrid::kToleranceNs) {
        start_ns = prev_norm_end_ns;
      } else if (start_ns < prev_norm_end_ns) {
        start_ns = prev_norm_end_ns;
      }
    }

    const int64_t duration_ns =
        natural > 0 ? grid.quantize_duration(ClockTime(natural)).nanoseconds() : 0;
    out.push_back(TimelineLayout{start_ns, duration_ns});

    prev_raw_end_ns   = natural > 0 ? raw_start + natural : raw_start;
    prev_norm_end_ns  = start_ns + duration_ns;
    prev_has_duration = natural > 0;
    has_prev          = true;
  }

  return out;
}

}  // namespace avf