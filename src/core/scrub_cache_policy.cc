#include "avf/core/scrub_cache_policy.h"

#include <algorithm>
#include <cmath>

namespace avf {

ProxyDims scrub_proxy_dims(int32_t src_w, int32_t src_h, int32_t max_dim) noexcept {
    const int32_t md      = max_dim > 0 ? max_dim : 960;
    const int32_t longest = std::max(src_w, src_h);
    const double  scale   = (longest > md) ? static_cast<double>(md) /
                                                 static_cast<double>(longest)
                                           : 1.0;
    ProxyDims d;
    d.w = std::max(2, static_cast<int32_t>(std::lround(src_w * scale)));
    d.h = std::max(2, static_cast<int32_t>(std::lround(src_h * scale)));
    return d;
}

int64_t scrub_timeline_pts(int64_t src_pts, int64_t clip_start, int64_t source_in,
                           double speed) noexcept {
    const double  sp      = speed > 0.0 ? speed : 1.0;
    const int64_t src_off = src_pts - source_in;
    return clip_start + static_cast<int64_t>(std::llround(src_off / sp));
}

int64_t scrub_eviction_distance(int64_t timeline_pts, int64_t center) noexcept {
    if (timeline_pts == INT64_MIN) return 0;
    return std::llabs(timeline_pts - center);
}

bool scrub_evict_before(bool protect_a, int64_t dist_a, uint64_t seq_a,
                        bool protect_b, int64_t dist_b, uint64_t seq_b) noexcept {
    // Unprotected (dense) entries always evict before protected (coarse) ones.
    if (protect_a != protect_b) return !protect_a;
    if (dist_a != dist_b) return dist_a > dist_b;
    return seq_a < seq_b;
}

}  // namespace avf
