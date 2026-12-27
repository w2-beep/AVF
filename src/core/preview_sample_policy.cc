#include "avf/core/preview_sample_policy.h"

namespace avf {

int64_t preview_pts_distance(int64_t t_ns, int64_t frame_pts_ns) noexcept {
    if (frame_pts_ns == INT64_MIN) return INT64_MAX;
    return t_ns >= frame_pts_ns ? t_ns - frame_pts_ns : frame_pts_ns - t_ns;
}

bool preview_is_exact(bool got, bool bracketed, bool reached_eos,
                      int64_t distance_ns, int64_t tolerance_ns) noexcept {
    return got && (bracketed || reached_eos || distance_ns <= tolerance_ns);
}

PreviewFallback preview_fallback(bool proxy_available, bool has_last,
                                 bool got) noexcept {
    if (proxy_available) return PreviewFallback::kProxy;
    if (has_last)        return PreviewFallback::kHoldLast;
    if (got)             return PreviewFallback::kColdAccept;
    return PreviewFallback::kBlack;
}

PreviewFallback preview_fallback_closer(bool proxy_available,
    int64_t proxy_distance_ns,
    bool has_last,
    int64_t last_distance_ns,
    bool got,
    int64_t pump_distance_ns) noexcept {
    // Best full-resolution candidate distance (prefer pump over hold-last on tie).
    int64_t best_full_dist = INT64_MAX;
    PreviewFallback best_full = PreviewFallback::kBlack;
    if (got && pump_distance_ns >= 0 && pump_distance_ns < best_full_dist) {
        best_full_dist = pump_distance_ns;
        best_full      = PreviewFallback::kColdAccept;
    }
    if (has_last && last_distance_ns >= 0 && last_distance_ns < best_full_dist) {
        best_full_dist = last_distance_ns;
        best_full      = PreviewFallback::kHoldLast;
    }
    if (!proxy_available) {
        return best_full != PreviewFallback::kBlack
        ? best_full
        : preview_fallback(false, has_last, got);
    }
    if (best_full != PreviewFallback::kBlack &&
    proxy_distance_ns >= 0 &&
    best_full_dist <= proxy_distance_ns) {
        return best_full;
    }
    return PreviewFallback::kProxy;
}

}  // namespace avf
