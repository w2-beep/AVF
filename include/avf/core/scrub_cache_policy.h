// Scrub-Cache policy — the pure arithmetic behind the per-track Scrub Cache of
// Proxy Frames (ADR-0013 proxies, ADR-0014 GPU downscale, ADR-0015 sliding
// window eviction, ADR-0017 variable Speed).
//
// ScrubCache itself is all GL contexts, upload threads and std::map churn, but a
// few of its decisions are pure value arithmetic that drive correctness and are
// easy to get subtly wrong: where a (clip, source-pts) proxy lands on the
// timeline under a clip's Speed, how far that is from the eviction center, which
// of two entries should retire first, and what size a downscaled proxy texture
// is. Those live here, free of GL/threads, so the cache stays a thin adapter and
// the metrics are host-testable. Timestamps are nanoseconds.
#pragma once

#include <cstdint>

namespace avf {

// Downscaled proxy texture dimensions: the source's long edge is clamped to
// `max_dim` (<=0 means the 960 default), preserving aspect ratio, with a 2px
// floor so a tiny source never yields a zero-size texture (ADR-0014).
struct ProxyDims {
    int32_t w = 2;
    int32_t h = 2;
};
[[nodiscard]] ProxyDims scrub_proxy_dims(int32_t src_w, int32_t src_h,
                                         int32_t max_dim) noexcept;

// Map a proxy's source-pts to timeline-pts through its clip's placement and
// Speed: clip_start + round((src_pts - source_in) / speed). For uniform Speed
// (M1) this equals VideoTrack's ClipTimeMap exactly, keeping the dense window
// and the eviction metric in the same timeline coordinate (ADR-0017). A speed
// <= 0 is treated as 1.0.
[[nodiscard]] int64_t scrub_timeline_pts(int64_t src_pts, int64_t clip_start,
                                         int64_t source_in, double speed) noexcept;

// Eviction metric: |timeline_pts - center|. A timeline_pts of INT64_MIN means
// "layout unknown for this entry" and collapses to distance 0, so such entries
// fall back to pure insertion-order (FIFO) eviction via the seq tiebreaker.
[[nodiscard]] int64_t scrub_eviction_distance(int64_t timeline_pts,
                                              int64_t center) noexcept;

// Eviction ranking (ADR-0015 + coarse-protect amendment): should entry A retire
// before entry B? UNPROTECTED entries always retire before PROTECTED ones, so the
// whole-timeline coarse safety grid (protect=true) survives dense-window churn
// during a fast wide scrub. Within the same protection tier: farthest from center
// goes first; an older insertion seq breaks ties (FIFO under tie).
[[nodiscard]] bool scrub_evict_before(bool protect_a, int64_t dist_a, uint64_t seq_a,
                                      bool protect_b, int64_t dist_b,
                                      uint64_t seq_b) noexcept;

}  // namespace avf
