#include "avf/core/landmark_predictor.h"

#include <algorithm>

namespace avf {

LandmarkSet predict_landmarks(const LandmarkSet& prev, double prev_t,
                              const LandmarkSet& cur, double cur_t,
                              double query_t, double max_horizon_s,
                              double gain) {
    if (cur.empty()) return {};
    // No usable velocity: pass the newest detection through untouched.
    if (prev.size() != cur.size() || cur_t <= prev_t) return cur;

    double horizon = query_t - cur_t;
    if (horizon < 0.0) horizon = 0.0;
    if (horizon > max_horizon_s) horizon = max_horizon_s;

    const double factor = gain * horizon / (cur_t - prev_t);
    if (factor == 0.0) return cur;

    LandmarkSet out(cur.size());
    for (std::size_t i = 0; i < cur.size(); ++i) {
        const float px = cur[i].x + static_cast<float>((cur[i].x - prev[i].x) * factor);
        const float py = cur[i].y + static_cast<float>((cur[i].y - prev[i].y) * factor);
        const float pz = cur[i].z + static_cast<float>((cur[i].z - prev[i].z) * factor);
        out[i].x = std::clamp(px, 0.0f, 1.0f);
        out[i].y = std::clamp(py, 0.0f, 1.0f);
        out[i].z = pz;
    }
    return out;
}

}  // namespace avf