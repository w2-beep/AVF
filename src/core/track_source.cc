#include "avf/core/track_source.h"

namespace avf {

int64_t clamp_source_time_ns(int64_t requested_ns, int64_t duration_ns) noexcept {
    if (requested_ns < 0) requested_ns = 0;
    if (duration_ns > 0 && requested_ns >= duration_ns) {
        requested_ns = duration_ns - 1;
    }
    return requested_ns;
}

SeekLandingStep seek_landing_observe(SeekLanding& s, int64_t frame_pts,
                                     int64_t target_ns) noexcept {
    SeekLandingStep r;
    if (!s.has_first) {
        s.first_pts = frame_pts;
        s.has_first = true;
        r.is_first  = true;
    }
    if (frame_pts <= target_ns && (!s.has_target || frame_pts > s.target_pts)) {
        s.target_pts = frame_pts;
        s.has_target = true;
        r.is_target  = true;
    }
    if (frame_pts > target_ns) r.stop = true;
    return r;
}

SeekLandingPick seek_landing_choose(const SeekLanding& s, int64_t target_ns,
                                    int64_t tolerance_ns) noexcept {
    if (s.has_target) return SeekLandingPick::Target;
    if (s.has_first && s.first_pts >= target_ns &&
        s.first_pts - target_ns <= tolerance_ns) {
        return SeekLandingPick::NearFutureFirst;
    }
    return SeekLandingPick::None;
}

bool seek_frame_is_stale(int64_t frame_pts, int64_t latched_ns,
                         int64_t tolerance_ns) noexcept {
    const int64_t delta =
        (latched_ns >= frame_pts) ? (latched_ns - frame_pts) : (frame_pts - latched_ns);
    return delta > tolerance_ns;
}

bool cache_floor_is_exact(int64_t floor_pts, int64_t target_ns,
                          int64_t tolerance_ns) noexcept {
    if (floor_pts == INT64_MIN) return false;   // nothing cached at/under target
    if (floor_pts > target_ns) return false;    // not a valid predecessor
    return (target_ns - floor_pts) <= tolerance_ns;
}

bool cache_floor_covers_target(int64_t floor_pts, int64_t target_ns,
                               int64_t frame_dur_ns) noexcept {
    if (floor_pts == INT64_MIN) return false;   // nothing cached at/under target
    if (frame_dur_ns <= 0) return false;         // unknown cadence -> need ceiling
    if (floor_pts > target_ns) return false;     // not a valid predecessor
    return (target_ns - floor_pts) < frame_dur_ns;
}

bool cache_next_is_contiguous(int64_t cursor_pts, int64_t next_pts,
                              int64_t max_gap_ns) noexcept {
    if (next_pts == INT64_MIN) return false;      // nothing cached after cursor
    if (cursor_pts == INT64_MIN) return true;     // no cursor -> accept earliest
    if (next_pts <= cursor_pts) return false;     // not a successor
    return (next_pts - cursor_pts) <= max_gap_ns;
}

int64_t contiguity_gap_ns(int64_t frame_dur_ns) noexcept {
    // 3 frame durations of slack (adjacent + jitter/one-drop) when the cadence is
    // known; a fixed 100ms when it isn't. This is the one definition of "adjacent
    // vs hole" — VideoTrackSource's HIT and read-ahead gates both read it.
    constexpr int64_t kContiguousGapFrames     = 3;
    constexpr int64_t kContiguousGapFallbackNs = 100'000'000LL;  // cadence unknown
    return frame_dur_ns > 0 ? frame_dur_ns * kContiguousGapFrames
                            : kContiguousGapFallbackNs;
}

bool seek_prefer_forward_decode(int64_t cursor_pts, int64_t target_ns,
                                int64_t floor_keyframe_ns, int64_t frame_dur_ns,
                                int64_t max_forward_frames,
                                int64_t flush_equiv_frames) noexcept {
    if (frame_dur_ns <= 0) return false;          // unknown cadence -> seek
    if (cursor_pts == INT64_MIN) return false;    // no streaming cursor -> seek
    if (target_ns <= cursor_pts) return false;    // backward / same -> seek
    if (floor_keyframe_ns == INT64_MIN) return false;  // no index -> degrade to seek

    const int64_t fwd = (target_ns - cursor_pts) / frame_dur_ns;
    if (fwd > max_forward_frames) return false;   // hard cap: interaction jank

    int64_t from_kf = (target_ns - floor_keyframe_ns) / frame_dur_ns;
    if (from_kf < 0) from_kf = 0;                 // keyframe should be <= target
    return fwd <= flush_equiv_frames + from_kf;
}

}  // namespace avf
