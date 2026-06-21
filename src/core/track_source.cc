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

}  // namespace avf
