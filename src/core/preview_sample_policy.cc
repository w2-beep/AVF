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

}  // namespace avf
