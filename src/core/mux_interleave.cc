#include "avf/core/mux_interleave.h"

namespace avf {

bool mux_within_lead_window(int64_t pkt_pts_us, int64_t other_last_written_us,
                            bool other_active, int64_t lead_window_us) noexcept {
    if (!other_active) return true;
    if (other_last_written_us == INT64_MIN) return true;
    return pkt_pts_us <= other_last_written_us + lead_window_us;
}

}  // namespace avf
