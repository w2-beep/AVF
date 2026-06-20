// Scrub-Cache background fill plan — the pure geometry of the adaptive-density
// sweep that pre-fills a track's Scrub Cache (ADR-0015, ADR-0017 Speed).
//
// VideoTrack runs a background worker that streams each clip forward and
// enqueues Proxy Frames at an adaptive cadence: dense near the live Scrub Window
// center, coarse elsewhere, with a "reseed" (direct seek) shortcut when the user
// jumps far inside a clip. Where those frames land in TIMELINE-time is computed
// by the clip's PlacedClipMap (already core, ADR-0017), but the cadence and
// reseed *decisions* on top of those mapped values are pure arithmetic that is
// easy to get subtly wrong (the 2x hysteresis, the overlap guard that stopped a
// 29k-reseed spin). They live here, free of GL/threads/codecs, so the worker
// stays a thin adapter. All times are timeline-nanoseconds unless noted.
#pragma once

#include <cstdint>

namespace avf {

// Live Scrub Window: where the user is centered and how the fill cadence is
// shaped around it. dense_interval applies within +/- dense_span of the center;
// coarse_interval elsewhere.
struct ScrubFillWindow {
    int64_t center_ns         = 0;
    int64_t dense_span_ns     = 0;
    int64_t dense_interval_ns = 0;
    int64_t coarse_interval_ns = 0;
};

// Sampling interval for a frame at timeline-pts `tl_pts`: dense when within
// +/- dense_span of the center, coarse otherwise.
[[nodiscard]] int64_t scrub_fill_interval(int64_t tl_pts,
                                          const ScrubFillWindow& w) noexcept;

// The dense window's timeline bounds [lo, hi] = center +/- dense_span.
struct ScrubDenseBounds {
    int64_t lo_ns = 0;
    int64_t hi_ns = 0;
};
[[nodiscard]] ScrubDenseBounds scrub_dense_bounds(const ScrubFillWindow& w) noexcept;

// Does the dense window intersect a clip's timeline extent [clip_ts, clip_te)?
// When it doesn't (the center sits in another clip) the reseed path must be
// skipped or the distance check stays true forever and the sweep spins.
[[nodiscard]] bool scrub_dense_overlaps_clip(const ScrubFillWindow& w,
                                             int64_t clip_ts_ns,
                                             int64_t clip_te_ns) noexcept;

// Should the sweep reseed (seek straight to the dense front) instead of
// streaming forward? True iff the dense window overlaps this clip AND the decode
// cursor is more than 2x dense_span (timeline) from the center AND the dense
// front maps to a source-time strictly past the clip's in-point (else a seek
// would land at/before where streaming already is). The 2x hysteresis keeps
// small drags inside the dense region from thrash-seeking.
[[nodiscard]] bool scrub_need_reseed(const ScrubFillWindow& w, int64_t cur_tl_ns,
                                     int64_t clip_ts_ns, int64_t clip_te_ns,
                                     int64_t dense_front_src_ns,
                                     int64_t clip_in_ns) noexcept;

// Next sampling threshold (timeline) after enqueuing a proxy at `tl_pts` with
// the picked `interval_ns`. A non-positive interval falls back to
// `default_interval_ns` so the grid always advances.
[[nodiscard]] int64_t scrub_next_sample_tl(int64_t tl_pts, int64_t interval_ns,
                                           int64_t default_interval_ns) noexcept;

}  // namespace avf
