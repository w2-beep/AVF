#include "avf/core/landmark_smoother.h"

namespace avf {

LandmarkSmoother::LandmarkSmoother(double min_cutoff, double beta, double d_cutoff)
    : min_cutoff_(min_cutoff), beta_(beta), d_cutoff_(d_cutoff) {}

LandmarkSet LandmarkSmoother::smooth(const LandmarkSet& raw, double t_seconds) {
    if (raw.empty()) {
        filters_.clear();  // no face - start fresh next time
        return {};
    }
    const size_t need = raw.size() * 3;
    if (filters_.size() != need) {
        filters_.clear();
        filters_.reserve(need);
        for (size_t i = 0; i < need; ++i) {
            filters_.emplace_back(min_cutoff_, beta_, d_cutoff_);
        }
    }
    LandmarkSet out(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        out[i].x = static_cast<float>(filters_[i * 3 + 0].filter(raw[i].x, t_seconds));
        out[i].y = static_cast<float>(filters_[i * 3 + 1].filter(raw[i].y, t_seconds));
        out[i].z = static_cast<float>(filters_[i * 3 + 2].filter(raw[i].z, t_seconds));
    }
    return out;
}

void LandmarkSmoother::reset() { filters_.clear(); }

}  // namespace avf