// Decoded-frame pool policy — the pure decisions of the preview GL frame cache
// (ADR-0002/0004 random-access frame provider).
//
// `GlFrameCache` (video_track_source.cc) owns two unrelated things: GL texture
// lifecycle (gen/blit/delete, SurfaceTexture latching) and the pool *policy*
// (which cached frame answers a query, when to evict, when a slot's texture can
// be reused). The policy is a pure function of the pool's PTS list and lease
// refcounts; it lives here, host-tested, so the cache is left as a thin GL
// adapter. Times are nanoseconds; PTS are in the pool's insertion order.
#pragma once

#include <cstddef>
#include <cstdint>

namespace avf {

// --- capacity / slot reuse (acquire_slot_) --------------------------------

// The pool is at capacity: a new frame requires evicting one first.
[[nodiscard]] bool frame_pool_full(size_t pool_size, size_t budget) noexcept;

// Byte-budget form of the same test (ADR-0045): the multi-GOP GOP Cache is
// bounded by resident texture bytes, not a frame count, because a full-res
// frame's size varies with source resolution.
[[nodiscard]] bool frame_pool_over_budget(size_t resident_bytes,
                                          size_t budget_bytes) noexcept;

// GOP-aware LRU eviction (ADR-0045): pick the least-recently-used *group*
// (keyframe-group / GOP prefix) to evict whole, so retained bytes stay a
// still-hittable contiguous prefix. `group_ids[i]` is entry i's group id
// (its GOP's keyframe pts) and `stamps[i]` is that group's last-use stamp
// (a monotonic counter bumped on hit/insert). The group currently being
// filled is passed as `protect_group` and is never chosen (evicting it would
// drop the frames we are decoding right now). Returns the group id with the
// smallest stamp among unprotected groups, or `INT64_MIN` when the only
// resident group is the protected one (the caller then FIFO-trims that group).
[[nodiscard]] int64_t frame_pool_lru_group(const int64_t* group_ids,
                                           const int64_t* stamps, size_t n,
                                           int64_t protect_group) noexcept;

// An evicted slot's GL texture object may be re-rendered into only when nothing
// outside the cache still references it. `use_count` is the evicted lease's
// shared_ptr use_count (<= 1 means the cache held the only reference).
[[nodiscard]] bool frame_texture_reusable(long use_count) noexcept;

// --- PTS queries over the pool's insertion-ordered pts list ---------------
// Each returns an index into `pts` (or -1 when none matches). `pts` must be the
// pool entries' PTS in pool order; ties resolve to the first matching entry, to
// match the original linear scans.

// Largest pts <= target — the cached frame that "lands" on `target`.
[[nodiscard]] int frame_pool_latest_le(const int64_t* pts, size_t n,
                                       int64_t target) noexcept;

// Exact pts == target (skip re-decoding a frame already cached).
[[nodiscard]] int frame_pool_exact(const int64_t* pts, size_t n,
                                   int64_t target) noexcept;

// Smallest pts > target — the next frame after `target`.
[[nodiscard]] int frame_pool_after(const int64_t* pts, size_t n,
                                   int64_t target) noexcept;

// Any cached frame strictly after `target`.
[[nodiscard]] bool frame_pool_has_after(const int64_t* pts, size_t n,
                                        int64_t target) noexcept;

}  // namespace avf
