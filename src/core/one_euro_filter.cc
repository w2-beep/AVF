#include "avf/core/one_euro_filter.h"

#include <cmath>

namespace avf {

namespace {
// Exponential-smoothing factor for a given low-pass cutoff (Hz) and time step.
double smoothing_alpha(double cutoff, double dt) {
    const double tau = 1.0 / (2.0 * M_PI * cutoff);
    return 1.0 / (1.0 + tau / dt);
}
}  // namespace

OneEuroFilter::OneEuroFilter(double min_cutoff, double beta, double d_cutoff)
    : min_cutoff_(min_cutoff), beta_(beta), d_cutoff_(d_cutoff) {}

double OneEuroFilter::filter(double value, double t_seconds) {
    if (!has_prev_) {
        has_prev_   = true;
        x_prev_raw_ = value;
        x_prev_hat_ = value;
        dx_prev_hat_ = 0.0;
        t_prev_     = t_seconds;
        return value;
    }
    double dt = t_seconds - t_prev_;
    if (dt <= 0.0) dt = 1e-6;  // guard against non-advancing time

    // Filtered derivative, then a speed-adaptive cutoff: fast motion (large
    // |dx|) raises the cutoff so the value low-pass loosens and lag drops.
    const double dx     = (value - x_prev_raw_) / dt;
    const double ad     = smoothing_alpha(d_cutoff_, dt);
    const double dx_hat = ad * dx + (1.0 - ad) * dx_prev_hat_;
    const double cutoff = min_cutoff_ + beta_ * std::fabs(dx_hat);

    const double a     = smoothing_alpha(cutoff, dt);
    const double x_hat = a * value + (1.0 - a) * x_prev_hat_;

    x_prev_raw_ = value;
    x_prev_hat_ = x_hat;
    dx_prev_hat_ = dx_hat;
    t_prev_     = t_seconds;
    return x_hat;
}

void OneEuroFilter::reset() { has_prev_ = false; }

}  // namespace avf