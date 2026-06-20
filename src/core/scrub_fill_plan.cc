#include "avf/core/scrub_fill_plan.h"

#include <cstdlib>

namespace avf {

int64_t scrub_fill_interval(int64_t tl_pts, const ScrubFillWindow& w) noexcept {
    const int64_t dist = std::llabs(tl_pts - w.center_ns);
    return (dist <= w.dense_span_ns) ? w.dense_interval_ns : w.coarse_interval_ns;
}

ScrubDenseBounds scrub_dense_bounds(const ScrubFillWindow& w) noexcept {
    return ScrubDenseBounds{w.center_ns - w.dense_span_ns,
                            w.center_ns + w.dense_span_ns};
}

bool scrub_dense_overlaps_clip(const ScrubFillWindow& w, int64_t clip_ts_ns,
                               int64_t clip_te_ns) noexcept {
    const ScrubDenseBounds b = scrub_dense_bounds(w);
    return b.lo_ns < clip_te_ns && b.hi_ns > clip_ts_ns;
}

bool scrub_need_reseed(const ScrubFillWindow& w, int64_t cur_tl_ns,
                       int64_t clip_ts_ns, int64_t clip_te_ns,
                       int64_t dense_front_src_ns, int64_t clip_in_ns) noexcept {
    const int64_t reseed_threshold = 2 * w.dense_span_ns;
    return scrub_dense_overlaps_clip(w, clip_ts_ns, clip_te_ns) &&
           std::llabs(w.center_ns - cur_tl_ns) > reseed_threshold &&
           dense_front_src_ns > clip_in_ns;
}

int64_t scrub_next_sample_tl(int64_t tl_pts, int64_t interval_ns,
                             int64_t default_interval_ns) noexcept {
    return tl_pts + (interval_ns > 0 ? interval_ns : default_interval_ns);
}

}  // namespace avf
