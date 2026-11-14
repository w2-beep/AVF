// predict_landmarks - latency compensation for the Landmark Set. The Landmark
// Detector runs asynchronously and finishes tens of milliseconds after the
// frame it analyzed was captured, so the newest available set describes where
// the face WAS, not where it is on screen now. This extrapolates each point
// forward along its recent velocity to the caller's query time, so Face Effects
// and the debug overlay track a moving face instead of trailing it.
//
// Pure value logic (host-testable). Two consecutive smoothed sets (with their
// capture timestamps) define the velocity; a query time in the future produces
// the predicted set. Static faces (zero velocity) pass through unchanged, so
// the validated at-rest placement never regresses.
#pragma once

#include "avf/core/landmark_set.h"

namespace avf {

// Linear per-point extrapolation from two timestamped Landmark Sets.
//   prev/cur     - consecutive smoothed sets (cur is the newest detection).
//   prev_t/cur_t - their capture times in seconds (same monotonic clock as
//                  query_t; use the frame's capture/submit time, not the
//                  detection-complete time, so the horizon covers the full
//                  pipeline latency).
//   query_t      - the time to predict for (e.g. the present/render time).
//   max_horizon_s- clamps (query_t - cur_t) so a stalled detector cannot fling
//                  points arbitrarily far.
//   gain         - scales the extrapolation (1.0 = full compensation; <1.0 is
//                  a conservative under-shoot that avoids overshoot on sudden
//                  direction changes).
//
// Returns cur unchanged when velocity cannot be formed (no prior set, size
// mismatch, or non-increasing timestamps), and an empty set when cur is empty.
// Predicted x/y are clamped to [0,1]; z is extrapolated without clamping.
LandmarkSet predict_landmarks(const LandmarkSet& prev, double prev_t,
                              const LandmarkSet& cur, double cur_t,
                              double query_t, double max_horizon_s = 0.1,
                              double gain = 1.0);

}  // namespace avf