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

}  // namespace avf
