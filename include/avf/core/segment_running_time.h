// Segment time mapping — the rate-aware conversion between a stream's buffer PTS
// and the pipeline running-time used for clock scheduling, and its inverse.
//
// A Segment (core/event.h) describes how a stream's timestamps map onto the
// playing timeline: a `start` offset, a running-time `base`, and a playback
// `rate` (Speed). The video sink uses this both ways — forward to schedule each
// frame against the clock (PTS -> running-time) and inverse to answer "where are
// we now?" (clock -> position). The rate scaling and the not-yet-in-segment
// clamp are easy to get subtly wrong, so the math lives here as pure functions
// over the core Segment/ClockTime types, host-testable away from EGL/threads.
#pragma once

#include "avf/core/clock_time.h"
#include "avf/core/event.h"  // Segment

namespace avf {

// Forward map: a buffer's PTS to pipeline running-time.
//   running = base + (pts - start) / rate
// An invalid PTS yields kClockTimeNone; a near-zero rate is treated as 1.0.
[[nodiscard]] ClockTime segment_running_time(const Segment& seg,
                                             ClockTime pts) noexcept;

// Inverse map: the stream position to report for a clock reading `now`, given the
// sink's `base_time` (so running = now - base_time).
//   position = start + (running - base) * rate
// Clamped to `start` while running-time is still before the segment's base
// (playback hasn't entered the segment yet). A near-zero rate is treated as 1.0.
[[nodiscard]] ClockTime segment_position(const Segment& seg, ClockTime base_time,
                                         ClockTime now) noexcept;

}  // namespace avf
