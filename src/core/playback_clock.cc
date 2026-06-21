#include "avf/core/playback_clock.h"

namespace avf {

int64_t snap_to_grid(int64_t ns, int64_t frame_dur_ns) noexcept {
    if (ns <= 0) return 0;
    return frame_dur_ns > 0 ? (ns / frame_dur_ns) * frame_dur_ns : ns;
}

TickAdvance advance_tick(int64_t cur_tick_ns, int64_t frame_dur_ns,
                         int64_t master_now_ns,
                         int64_t late_drop_threshold_ns) noexcept {
    TickAdvance r;
    r.tick_ns = cur_tick_ns + frame_dur_ns;
    if (master_now_ns >= 0 &&
        master_now_ns - r.tick_ns > late_drop_threshold_ns) {
        r.tick_ns = snap_to_grid(master_now_ns, frame_dur_ns);
        r.dropped = true;
    }
    return r;
}

WarmupGate warmup_gate(bool audio_master, int64_t master_now_ns,
                       int64_t mono_now_ns, int64_t cur_deadline_ns,
                       int64_t warmup_cap_ns) noexcept {
    WarmupGate g;
    if (!audio_master || master_now_ns >= 0) {
        g.deadline_ns = -1;
        g.hold        = false;
        return g;
    }
    g.deadline_ns = (cur_deadline_ns < 0) ? mono_now_ns + warmup_cap_ns
                                          : cur_deadline_ns;
    g.hold        = mono_now_ns < g.deadline_ns;
    return g;
}

bool playback_at_eos(bool all_eos, int64_t tick_ns, int64_t dur_ns) noexcept {
    return all_eos && dur_ns > 0 && tick_ns >= dur_ns;
}

bool forward_resume_ready(bool forward_primed, int64_t ring_min_ns,
                          int64_t ring_max_ns, int64_t resume_ns,
                          int64_t tolerance_ns) noexcept {
    if (!forward_primed) return false;
    if (ring_min_ns == INT64_MIN || ring_max_ns == INT64_MIN) return false;
    return resume_ns >= ring_min_ns - tolerance_ns &&
           resume_ns <= ring_max_ns + tolerance_ns;
}

}  // namespace avf
