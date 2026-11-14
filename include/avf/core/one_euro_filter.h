// OneEuroFilter - the 1€ low-pass filter (Casiez et al. 2012) for smoothing a
// noisy scalar sampled over time. It trades lag for jitter adaptively: it
// smooths hard when the signal is slow (killing jitter) and loosens as the
// signal speeds up (killing lag), which is exactly what a Landmark Set needs
// between Landmark Detector updates (ADR-0050). Pure value logic, host-testable;
// LandmarkSmoother applies one filter per landmark coordinate.
#pragma once

namespace avf {

class OneEuroFilter {
public:
    // min_cutoff (Hz): the smoothing floor at rest - lower = smoother/laggier.
    // beta: speed coefficient - higher = less lag when the signal moves fast.
    // d_cutoff (Hz): cutoff for the derivative estimate.
    OneEuroFilter(double min_cutoff, double beta, double d_cutoff = 1.0);

    // Filter one sample taken at absolute time t (seconds). Returns the smoothed
    // value. Samples must be fed in non-decreasing time order.
    double filter(double value, double t_seconds);

    // Forget all history - the next sample is treated as a first sample.
    void reset();

private:
    double min_cutoff_;
    double beta_;
    double d_cutoff_;
    bool   has_prev_     = false;
    double x_prev_raw_   = 0.0;  // last raw input (for the derivative estimate)
    double x_prev_hat_   = 0.0;  // last filtered value
    double dx_prev_hat_  = 0.0;  // last filtered derivative
    double t_prev_       = 0.0;  // last sample time (seconds)
};

}  // namespace avf