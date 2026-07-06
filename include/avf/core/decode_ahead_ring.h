// Decode-ahead ring policy — the pure decisions behind the preview pump's
// bounded, timeline-stamped ready-ring (ADR-0011 producer/consumer, ADR-0017
// variable-speed).
//
// VideoTrackPump runs a background decode thread that keeps ONE track decoded a
// little ahead of the playhead in a ring of timeline-stamped frames; the
// Compositor samples that ring read-only by timeline time. Three decisions in
// that loop are pure functions of frame timestamps + the playhead + a few
// tunables — and each is subtle enough to be worth testing in isolation:
//   * the decode gate (depth target vs. memory ceiling, the self-lock trap),
//   * front eviction (retire frames behind the playhead, keep the covering one),
//   * the hold-last pick + "bracketed" exactness flag (speed-agnostic).
// They live here, free of GL / CachedFrame / threading, so the pump stays a thin
// adapter (the ClipTimeMap pattern). Timestamps are nanoseconds; a frame with no
// valid pts is represented by INT64_MIN.
#pragma once

#include <cstddef>
#include <cstdint>

namespace avf {

// Tunables for the preview decode-ahead ring.
struct DecodeAheadPolicy {
    // Keep this much timeline decoded past the playhead. Measured in timeline
    // nanoseconds (not frames) so the buffer depth is constant across speeds.
    int64_t ahead_ns = 500'000'000LL;
    // Hard memory ceiling: max decoded textures resident regardless of depth.
    std::size_t ring_max_frames = 24;
    // Keep this much history behind the playhead so a small backward composition
    // tick still hits a cached frame instead of a cold sample.
    int64_t evict_margin_ns = 120'000'000LL;
};

// Should the pump decode another frame? Gates on BOTH a timeline-depth target
// (ahead_ns, speed-agnostic) and the frame-count memory ceiling — whichever is
// hit first stops decode. `ring_max_ns` is the farthest resident pts, or
// INT64_MIN when the ring has no valid-pts frame.
[[nodiscard]] bool ring_decode_wanted(bool eos, int64_t playhead_ns,
                                      std::size_t ring_size, int64_t ring_max_ns,
                                      const DecodeAheadPolicy& p) noexcept;

// How many frames to drop from the FRONT of an ascending-pts ring. Retains the
// frame covering the playhead (latest pts <= playhead) and every frame after it,
// keeping `evict_margin_ns` of history; then enforces the memory ceiling. This
// is a pure function of the playhead, so calling it on either decode push or
// playhead move retires stale frames — the cure for the ring-full self-lock.
// `pts[i]` is INT64_MIN for a frame with no valid pts.
[[nodiscard]] std::size_t ring_evict_count(const int64_t* pts, std::size_t n,
                                           int64_t playhead_ns,
                                           const DecodeAheadPolicy& p) noexcept;

// Result of picking the ring frame to show at a timeline time.
struct RingPick {
    std::size_t index = 0;   // ring slot to display (0 = front fallback)
    bool        bracketed = false;
};

// Which ring frame to display at timeline time `t_ns` (hold-last): the latest
// frame with pts <= t. If none qualifies (t precedes everything resident), falls
// back to index 0 (front) with bracketed=false rather than flashing black.
// `bracketed` is true iff a frame strictly after t is ALSO resident — t then
// falls inside the covered span and the pick is the exact on-screen frame at any
// Speed (slow-mo frames sit far apart in timeline yet are still exact). Requires
// n > 0 (callers handle the empty ring before calling).
[[nodiscard]] RingPick ring_pick(const int64_t* pts, std::size_t n,
                                 int64_t t_ns) noexcept;

// After a reposition (do_seek), how many frames to KEEP from an ASCENDING-pts
// ring so only a contiguous forward run survives (ADR-0045 multi-GOP, seek→play
// continuity). A backward reposition leaves the ring holding the old run's
// far-ahead frames; those make the ring look forward-provisioned and starve the
// warm/decode. Keep every history/committed frame (pts <= landing_ns, plus
// no-pts INT64_MIN frames that sort to the front) and then the contiguous run
// from the landing — each next frame within `gap_ns` of the previous kept one —
// stopping at the first decode hole. Everything past that hole (the stale old
// run, seconds ahead) is dropped. Because the input is sorted ascending, the
// kept set is a front prefix, so the return value is the prefix length: the
// caller keeps pts[0..keep) and drops the tail. `gap_ns` is the reposition
// contiguity gap (see core::contiguity_gap_ns for the sibling in-GOP gap).
[[nodiscard]] std::size_t ring_reposition_keep(const int64_t* pts, std::size_t n,
                                               int64_t landing_ns,
                                               int64_t gap_ns) noexcept;

}  // namespace avf
