#include "avf/core/audio_pll.h"

#include <algorithm>

namespace avf {

int64_t audio_pll_origin_ns(int64_t anchor_sys_ns, int64_t anchor_pos_frames,
                            int32_t anchor_rate_hz) noexcept {
    if (anchor_rate_hz <= 0) return anchor_sys_ns;
    const int64_t elapsed_ns =
        (anchor_pos_frames * 1'000'000'000LL) / anchor_rate_hz;
    return anchor_sys_ns - elapsed_ns;
}

bool audio_pll_in_grace(int64_t rebase_ns, int64_t now_ns,
                        int64_t grace_ns) noexcept {
    return rebase_ns != 0 && (now_ns - rebase_ns) < grace_ns;
}

AudioPllCorrection audio_pll_correct(int64_t cur_base_ns, int64_t audio_origin_ns,
                                     int64_t base_offset_ns,
                                     const AudioPllParams& p) noexcept {
    const int64_t expected_base_ns = audio_origin_ns + base_offset_ns;
    const int64_t drift_ns         = cur_base_ns - expected_base_ns;
    AudioPllCorrection c;
    c.new_base_ns = cur_base_ns;
    c.drift_ns    = drift_ns;
    if (drift_ns > p.hard_resync_ns || drift_ns < -p.hard_resync_ns) {
        c.new_base_ns = expected_base_ns;
        c.hard_resync = true;
    } else if (drift_ns > 0) {
        c.new_base_ns -= std::min<int64_t>(drift_ns, p.max_slew_per_frame_ns);
    } else if (drift_ns < 0) {
        c.new_base_ns += std::min<int64_t>(-drift_ns, p.max_slew_per_frame_ns);
    }
    return c;
}

}  // namespace avf
