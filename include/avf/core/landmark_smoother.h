// LandmarkSmoother - temporal smoothing of a Landmark Set between Landmark
// Detector updates (ADR-0050). Holds one OneEuroFilter per landmark coordinate
// and applies it as sets arrive, turning the detector's jittery raw output into
// the smoothed Landmark Set the render path reads. Pure value logic,
// host-testable. An empty (no-face) set resets the filters so the next detected
// face starts fresh rather than smoothing across a gap.
#pragma once

#include <vector>

#include "avf/core/landmark_set.h"
#include "avf/core/one_euro_filter.h"

namespace avf {

class LandmarkSmoother {
public:
    // min_cutoff / beta mirror OneEuroFilter and apply to every coordinate.
    LandmarkSmoother(double min_cutoff, double beta, double d_cutoff = 1.0);

    // Smooth one raw Landmark Set sampled at absolute time t (seconds) and
    // return the smoothed set. An empty input passes through empty and clears
    // history.
    LandmarkSet smooth(const LandmarkSet& raw, double t_seconds);

    void reset();

private:
    double min_cutoff_;
    double beta_;
    double d_cutoff_;
    // One filter per coordinate: [point*3 + {0:x,1:y,2:z}]. Lazily sized to the
    // first non-empty set's landmark count.
    std::vector<OneEuroFilter> filters_;
};

}  // namespace avf