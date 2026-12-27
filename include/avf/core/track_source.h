// TrackSource random-access math — the pure decisions behind the by-time frame
// provider (ADR-0002 VideoTrackSource, refined by ADR-0004).
//
// VideoTrackSource/AudioTrackSource answer "give me the frame/block at source
// time T" by seeking to a keyframe below T and decoding forward until a frame
// covers T. Two parts of that are pure functions of timestamps — and both have
// a bug history worth pinning under host tests:
//   * clamping the requested source-time into the clip's playable range
//     (the off-by-one at the duration edge; shared by video + audio),
//   * choosing which decoded frame "lands" on T after a seek — the latest frame
//     at/under T, or a pragmatic near-future first frame, never a distant one
//     (the paused backward-seek "wrong full-screen track" regression).
// They live here, free of GL / codec / SurfaceTexture / mutex, so the sources
// stay thin adapters (the ClipTimeMap pattern). Times are nanoseconds; a missing
// timestamp is INT64_MIN.
#pragma once

#include <cstdint>

namespace avf {

// Clamp a requested source-time into the playable range. A negative request maps
// to 0; with a positive duration the result is capped at duration-1 (the last
// addressable instant). A non-positive duration (unknown) applies only the lower
// bound. Callers convert an invalid ClockTime to 0 and an invalid/zero duration
// to 0 before calling.
[[nodiscard]] int64_t clamp_source_time_ns(int64_t requested_ns,
                                           int64_t duration_ns) noexcept;

// Accumulator for the post-seek decode sweep: the earliest decoded frame seen
// and the latest one at/under the target. Seed with the defaults and fold each
// decoded frame's pts through seek_landing_observe in decode order. Presence is
// tracked by explicit flags (not a pts sentinel) so a frame whose pts is itself
// INT64_MIN cannot be mistaken for "none seen".
struct SeekLanding {
    int64_t first_pts  = INT64_MIN;  // valid iff has_first
    int64_t target_pts = INT64_MIN;  // valid iff has_target
    bool    has_first  = false;      // any frame observed this sweep
    bool    has_target = false;      // any frame at/under target_ns observed
};

// What folding one frame changed, so the caller can record the matching texture.
struct SeekLandingStep {
    bool is_first  = false;  // this frame is the earliest seen -> record as first
    bool is_target = false;  // this frame is the new best target -> record target
    bool stop      = false;  // overshoot (pts > target): prior target covers T
};

// Fold one decoded frame's pts into the landing accumulator (decode order).
[[nodiscard]] SeekLandingStep seek_landing_observe(SeekLanding& s,
                                                   int64_t frame_pts,
                                                   int64_t target_ns) noexcept;

// The final choice once the sweep stops.
enum class SeekLandingPick {
    None,             // nothing usable decoded
    Target,           // the latest frame at/under T
    NearFutureFirst,  // T fell before everything, but the first frame is within
                      // tolerance ahead — use it rather than a distant frame
};

// Pick the frame to return. Prefers the target (latest <= T). Otherwise accepts
// the first decoded frame only if it sits at/after T within tolerance_ns; a frame
// further in the future is rejected (the wrong-frame regression). tolerance_ns
// must be >= 0.
[[nodiscard]] SeekLandingPick seek_landing_choose(const SeekLanding& s,
                                                  int64_t target_ns,
                                                  int64_t tolerance_ns) noexcept;

// True iff a latched SurfaceTexture timestamp is too far from the codec frame's
// pts to be the same frame (a stale queued image left over from before the seek).
[[nodiscard]] bool seek_frame_is_stale(int64_t frame_pts, int64_t latched_ns,
                                       int64_t tolerance_ns) noexcept;

[[nodiscard]] bool seek_landing_first_frame_is_stray(const SeekLanding& s,
                                                    int64_t frame_pts,
                                                    int64_t target_ns,
                                                    int64_t tolerance_ns) noexcept;

// True iff a cached floor frame (the greatest cached pts <= target) sits close
// enough to the target to serve as its exact frame without re-decoding. The
// random-access cache brackets a target with a floor (<= T) and a ceiling (> T);
// when intermediate frames were never decoded the floor can be arbitrarily far
// below T. Accepting such a far floor is a double fault: it returns a stale frame
// AND leaves the streaming cursor parked at that far pts, so a subsequent forward
// play has to decode the whole hole to catch up (the seek->play freeze). Only a
// floor within tolerance_ns of T is the genuine predecessor. floor_pts == INT64_MIN
// (no floor cached) is never exact; tolerance_ns must be >= 0.
[[nodiscard]] bool cache_floor_is_exact(int64_t floor_pts, int64_t target_ns,
                                        int64_t tolerance_ns) noexcept;

// True iff the cached floor frame is provably THE frame that covers target —
// i.e. no undecoded frame can sit between them — so it can be served without any
// ceiling frame to bracket it. Under CFR the frame after floor lands at
// floor_pts + frame_dur_ns; if target is less than one frame past floor, that
// successor is already > target and floor is the covering frame regardless of
// whether the successor is currently cached.
//
// This is why it matters: the fast-path HIT normally also requires a contiguous
// cached ceiling (> target) to prove floor isn't a stale pre-hole frame. But a
// back-and-forth scrub that parks mid-clip on an exact frame keeps MISSing when
// the ceiling gets LRU-evicted by the pump's warm re-prime — each MISS re-decodes
// the SAME frame (~230ms flush+seek) and flashes a proxy. When floor covers
// target this gate short-circuits that: floor IS exact, ceiling is unnecessary.
// (cache_floor_is_exact's 100ms tolerance is deliberately looser and needs the
// ceiling as backstop; this is the strict, ceiling-free case. at_source_end is
// the analogous clip-end special case of "no ceiling needed".)
//
// floor_pts == INT64_MIN (nothing cached) never covers; a floor above target is
// not a valid predecessor; frame_dur_ns <= 0 (unknown cadence) returns false so
// the caller keeps the ceiling requirement.
[[nodiscard]] bool cache_floor_covers_target(int64_t floor_pts, int64_t target_ns,
                                             int64_t frame_dur_ns) noexcept;

// True iff the next cached frame after the cursor is its genuine contiguous
// successor, not a frame from a far disjoint cached region (ADR-0045 multi-GOP
// retention). The random-access pool can hold several disjoint GOP prefixes, so
// a global "smallest cached pts > cursor" lookup can land in a far GOP. The
// forward-advance read-ahead must NOT jump to it — doing so skips a decode hole
// and desyncs playback (the seek->play discontinuity). A frame within max_gap_ns
// of the cursor is the real successor (contiguous decode yields ~1 frame gaps);
// a larger gap is a hole and the caller must decode forward instead. next_pts ==
// INT64_MIN (nothing after) is never contiguous. cursor_pts == INT64_MIN (no
// cursor yet, e.g. the very first advance after open) accepts the earliest
// cached frame as the start (preserves pre-multi-GOP behaviour). max_gap_ns >= 0.
[[nodiscard]] bool cache_next_is_contiguous(int64_t cursor_pts, int64_t next_pts,
                                            int64_t max_gap_ns) noexcept;

// The single definition of the multi-GOP "contiguous decode" gap (ADR-0045): how
// far apart two cached frames may sit and still count as adjacent (same decoded
// run) rather than a hole into a far GOP. Contiguous decode yields ~1 frame gaps,
// so a few frame durations of slack absorbs cadence jitter / a dropped frame; a
// larger gap is a genuine decode hole. When the source cadence is unknown
// (frame_dur_ns <= 0) it falls back to a fixed span. This is the max_gap_ns fed
// to cache_next_is_contiguous; keeping it here stops the derivation being
// respelled at each call site.
[[nodiscard]] int64_t contiguity_gap_ns(int64_t frame_dur_ns) noexcept;

// The seek-vs-stream-forward decision for get_frame_at (ADR-0045). Streaming
// forward from the current cursor is always correct and, near the target,
// cheaper than a flush + keyframe seek. It is a frame-cost comparison, not a
// keyframe count:
//
//   cost(forward) = frames(cursor -> target)
//   cost(seek)    = flush_equiv_frames + frames(keyframe -> target)
//   forward  iff  cost(forward) <= cost(seek)   AND   within a hard frame cap
//
// Returns true only when ALL hold:
//   * frame_dur_ns > 0                 (known cadence; else seek)
//   * cursor_pts != INT64_MIN          (a valid streaming cursor exists)
//   * target_ns  >  cursor_pts         (a forward move; backward always seeks)
//   * floor_keyframe_ns != INT64_MIN   (index known; else degrade to seek)
//   * frames(cursor->target) <= max_forward_frames        (jank hard cap)
//   * frames(cursor->target) <= flush_equiv_frames + frames(keyframe->target)
//
// `floor_keyframe_ns` is the greatest keyframe pts <= target (INT64_MIN when the
// container has no usable index). Frame counts are (a - b) / frame_dur_ns.
[[nodiscard]] bool seek_prefer_forward_decode(int64_t cursor_pts,
                                              int64_t target_ns,
                                              int64_t floor_keyframe_ns,
                                              int64_t frame_dur_ns,
                                              int64_t max_forward_frames,
                                              int64_t flush_equiv_frames) noexcept;

[[nodiscard]] bool seek_should_capture_frame(bool has_first,
                                            int64_t frame_pts,
                                            int64_t target_ns,
                                            int64_t render_window_ns) noexcept;

enum class SeekDecodeMode : uint8_t {
    kExact       = 0,
    kInteractive = 1,
    kKeyframe    = 2,
    kForceWarm   = 3,
};
    
struct ScrubDecodePlan {
    int64_t render_window_ns = 0;
    int     max_decode_frames = 1200;
    bool    backward_move     = false;
};

[[nodiscard]] ScrubDecodePlan compute_scrub_decode_plan(
    SeekDecodeMode mode,
    int64_t target_ns,
    int64_t last_requested_target_ns,
    int64_t frame_dur_ns,
    int64_t target_kf_ns = INT64_MIN,
    int64_t prev_kf_ns   = INT64_MIN,
    bool    can_relay    = false) noexcept;
}  // namespace avf
