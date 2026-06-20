// Audio-master PLL — the pure arithmetic that slews the video sink's base_time
// to follow the audio clock (the audio track is the timing master; video paces
// to it). When playing with audio, the sink continuously nudges its base_time so
// frame scheduling tracks where audio actually is, with a grace window after a
// rebase and a hard-resync escape for large jumps.
//
// The control law — origin from the audio anchor, the re-anchor grace window,
// and the bounded slew vs. hard-resync decision — is pure integer math and is
// exactly the part whose edge cases caused garbled resume-after-pause. It lives
// here, free of the AAudio anchor poll / clock / mutex, so the sink stays a thin
// adapter and the law is host-testable. All times are nanoseconds.
#pragma once

#include <cstdint>

namespace avf {

// System-clock time at which the audio stream's frame 0 was played, derived from
// an anchor (a_sys, a_pos, a_rate): origin = a_sys - (a_pos / a_rate). A rate
// <= 0 is degenerate and returns a_sys unchanged (caller should guard).
[[nodiscard]] int64_t audio_pll_origin_ns(int64_t anchor_sys_ns,
                                          int64_t anchor_pos_frames,
                                          int32_t anchor_rate_hz) noexcept;

// Are we still inside the post-rebase grace window? After PAUSED->PLAYING / seek
// / first preroll the audio anchor may hand back a stale (frozen) sample for a
// poll or two; during the window the caller re-pins its offset and skips drift
// correction. rebase_ns == 0 means "no rebase pending" -> not in grace.
[[nodiscard]] bool audio_pll_in_grace(int64_t rebase_ns, int64_t now_ns,
                                      int64_t grace_ns) noexcept;

struct AudioPllParams {
    int64_t hard_resync_ns;        // |drift| beyond this -> snap to expected
    int64_t max_slew_per_frame_ns; // otherwise nudge by at most this per frame
};

struct AudioPllCorrection {
    int64_t new_base_ns = 0;
    int64_t drift_ns    = 0;       // cur_base - expected_base (for diagnostics)
    bool    hard_resync = false;   // true iff drift exceeded the hard-resync band
};

// One PLL correction step. `audio_origin_ns + base_offset_ns` is the base_time
// the audio clock implies; `cur_base_ns` is where it is now. The drift between
// them is removed instantly when it exceeds the hard-resync band (a glitch),
// otherwise nudged by at most max_slew_per_frame_ns toward the target so the
// correction is inaudible/invisible. Within the slew band the result moves
// toward expected; on zero drift it stays put.
[[nodiscard]] AudioPllCorrection audio_pll_correct(
    int64_t cur_base_ns, int64_t audio_origin_ns, int64_t base_offset_ns,
    const AudioPllParams& p) noexcept;

}  // namespace avf
