#pragma once

#include <cstdint>
#include <vector>

#include "avf/core/clock_time.h"

namespace avf {

struct TimelineFrame {
  int64_t index = 0;
};

struct TimelineSpan {
  TimelineFrame begin;
  TimelineFrame end;

  [[nodiscard]] int64_t frames() const noexcept { return end.index - begin.index; }
  [[nodiscard]] bool empty() const noexcept { return end.index <= begin.index; }
};

class TimelineGrid {
public:
  static constexpr int64_t kToleranceNs = 1'000;

  explicit TimelineGrid(int64_t frame_dur_ns = 0) noexcept;

  [[nodiscard]] int64_t frame_dur_ns() const noexcept { return frame_dur_ns_; }
  [[nodiscard]] bool valid() const noexcept { return frame_dur_ns_ > 0; }

  [[nodiscard]] TimelineFrame floor(ClockTime t) const noexcept;
  [[nodiscard]] TimelineFrame ceil(ClockTime t) const noexcept;

  [[nodiscard]] ClockTime time(TimelineFrame f) const noexcept;

  [[nodiscard]] int64_t duration_frames(ClockTime duration) const noexcept;
  [[nodiscard]] ClockTime quantize_duration(ClockTime duration) const noexcept;

  [[nodiscard]] TimelineSpan span_for(ClockTime start,
                                      ClockTime duration) const noexcept;

  [[nodiscard]] TimelineSpan normalize_span(ClockTime start,
                                            ClockTime end) const noexcept;

private:
  int64_t frame_dur_ns_ = 0;
};

struct TimelineLayoutInput {
  int64_t requested_start_ns = 0;
  int64_t natural_duration_ns = 0;
};

struct TimelineLayout {
  int64_t start_ns    = 0;
  int64_t duration_ns = 0;
};

[[nodiscard]] std::vector<TimelineLayout> normalize_track_layout(
    const std::vector<TimelineLayoutInput>& clips, const TimelineGrid& grid);

}  // namespace avf