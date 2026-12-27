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
        r.is_first = true;
    }
    if (frame_pts <= target_ns && (!s.has_target || frame_pts > s.target_pts)) {
        s.target_pts = frame_pts;
        s.has_target = true;
        r.is_target = true;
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

bool seek_landing_first_frame_is_stray(const SeekLanding& s,
                                       int64_t frame_pts,
                                       int64_t target_ns,
                                       int64_t tolerance_ns) noexcept {
    if (s.has_first) return false;
    return frame_pts > target_ns + tolerance_ns;
}

bool cache_floor_is_exact(int64_t floor_pts, int64_t target_ns,
                          int64_t tolerance_ns) noexcept {
    if (floor_pts == INT64_MIN) return false;  // nothing cached at/under target
    if (floor_pts > target_ns) return false;   // not a valid predecessor
    return (target_ns - floor_pts) <= tolerance_ns;
}

bool cache_floor_covers_target(int64_t floor_pts, int64_t target_ns,
                               int64_t frame_dur_ns) noexcept {
    if (floor_pts == INT64_MIN) return false;  // nothing cached at/under target
    if (frame_dur_ns <= 0) return false;       // unknown cadence -> need ceiling
    if (floor_pts > target_ns) return false;   // not a valid predecessor
    return (target_ns - floor_pts) < frame_dur_ns;
}

bool cache_next_is_contiguous(int64_t cursor_pts, int64_t next_pts,
                              int64_t max_gap_ns) noexcept {
    if (next_pts == INT64_MIN) return false;   // nothing cached after cursor
    if (cursor_pts == INT64_MIN) return true;  // no cursor -> accept earliest
    if (next_pts <= cursor_pts) return false;  // not a successor
    return (next_pts - cursor_pts) <= max_gap_ns;
}

int64_t contiguity_gap_ns(int64_t frame_dur_ns) noexcept {
    // 3 frame durations of slack (adjacent + jitter/one-drop) when the cadence is
    // known; a fixed 100ms when it isn't. This is the one definition of "adjacent
    // vs hole" - VideoTrackSource's HIT and read-ahead gates both read it.
    constexpr int64_t kContiguousGapFrames    = 3;
    constexpr int64_t kContiguousGapFallbackNs = 100'000'000LL; // cadence unknown
    return frame_dur_ns > 0 ? frame_dur_ns * kContiguousGapFrames
                            : kContiguousGapFallbackNs;
}

bool seek_prefer_forward_decode(int64_t cursor_pts, int64_t target_ns,
                                int64_t floor_keyframe_ns, int64_t frame_dur_ns,
                                int64_t max_forward_frames,
                                int64_t flush_equiv_frames) noexcept {
    if (frame_dur_ns <= 0) return false;       // unknown cadence -> seek
    if (cursor_pts == INT64_MIN) return false; // no streaming cursor -> seek
    if (target_ns <= cursor_pts) return false; // backward / same -> seek
    if (floor_keyframe_ns == INT64_MIN) return false; // no index -> degrade to seek

    const int64_t fwd = (target_ns - cursor_pts) / frame_dur_ns;
    if (fwd > max_forward_frames) return false; // hard cap: interaction jank

    int64_t from_kf = (target_ns - floor_keyframe_ns) / frame_dur_ns;
    if (from_kf < 0) from_kf = 0;              // keyframe should be <= target
    return fwd <= flush_equiv_frames + from_kf;
}

bool seek_should_capture_frame(bool has_first, int64_t frame_pts,
                               int64_t target_ns,
                               int64_t render_window_ns) noexcept {
    if (!has_first) return true;
    if (render_window_ns <= 0) return true;
    if (frame_pts >= target_ns) return true;
    return (target_ns - frame_pts) <= render_window_ns;
}

ScrubDecodePlan compute_scrub_decode_plan(SeekDecodeMode mode,
                                          int64_t target_ns,
                                          int64_t last_requested_target_ns,
                                          int64_t frame_dur_ns,
                                          int64_t target_kf_ns,
                                          int64_t prev_kf_ns,
                                          bool    can_relay) noexcept {
    constexpr int     kFullBudgetFrames        = 1200;
    constexpr int     kRelaySliceFrames        = 16;
    constexpr int     kSeekSliceFrames         = 8;
    constexpr int64_t kSlowDeltaThresholdNs    = 250'000'000LL;
    constexpr int64_t kFastDeltaThresholdNs    = 600'000'000LL;
    constexpr int64_t kDefaultForwardWinNs     = 150'000'000LL;

    const int64_t one_frame_ns =
        frame_dur_ns > 0 ? frame_dur_ns : 33'333'333LL;
    const int64_t four_frames_ns =
        (one_frame_ns * 4 > kDefaultForwardWinNs) ? (one_frame_ns * 4)
                                                  : kDefaultForwardWinNs;

    ScrubDecodePlan plan;
    const bool has_prev = (last_requested_target_ns != INT64_MIN);
    const int64_t delta_req =
        has_prev ? (target_ns - last_requested_target_ns) : 0;
    plan.backward_move = has_prev && (delta_req < 0);

    if (mode == SeekDecodeMode::kKeyframe) {
        plan.render_window_ns = one_frame_ns;
        plan.max_decode_frames = 1;
        return plan;
    }

    if (mode == SeekDecodeMode::kExact || mode == SeekDecodeMode::kForceWarm ||
        !has_prev) {
        plan.render_window_ns = 0;
        plan.max_decode_frames = kFullBudgetFrames;
        return plan;
    }

    const int64_t abs_delta = delta_req >= 0 ? delta_req : -delta_req;
    const bool have_kf_index =
        (target_kf_ns != INT64_MIN && prev_kf_ns != INT64_MIN);
    const bool same_gop = have_kf_index && (target_kf_ns == prev_kf_ns);

    if (plan.backward_move) {
        if (abs_delta > kFastDeltaThresholdNs && !same_gop) {
            plan.render_window_ns  = one_frame_ns;
            plan.max_decode_frames = 1;
            return plan;
        }
        plan.render_window_ns  = 0;
        plan.max_decode_frames = kFullBudgetFrames;
        return plan;
    }

    if (abs_delta <= kSlowDeltaThresholdNs) {
        plan.render_window_ns  = four_frames_ns;
        plan.max_decode_frames = kFullBudgetFrames;
        return plan;
    }

    if (can_relay) {
        plan.render_window_ns  = one_frame_ns;
        plan.max_decode_frames = kRelaySliceFrames;
        return plan;
    }

    const int64_t frames_from_kf =
        (target_kf_ns != INT64_MIN && target_ns >= target_kf_ns)
            ? ((target_ns - target_kf_ns) / one_frame_ns)
            : INT64_MAX;

    if (same_gop || frames_from_kf <= kSeekSliceFrames ||
        abs_delta <= kFastDeltaThresholdNs) {
        plan.render_window_ns  = one_frame_ns;
        plan.max_decode_frames = kSeekSliceFrames;
        return plan;
    }

    plan.render_window_ns  = one_frame_ns;
    plan.max_decode_frames = 1;
    return plan;
}

} // namespace avf