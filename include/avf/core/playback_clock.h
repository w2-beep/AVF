// Playback clock advance — the pure pacing decisions of the preview timeline
// loop (ADR-0003 consumer-owned pacing, ADR-0006 audio master clock).
//
// Editor::Impl::timeline_loop advances a composition tick at the project frame
// rate, paced off the audio master clock. Four of its decisions are pure
// functions of timestamps — and they are exactly the part that is otherwise only
// testable on-device, by eye, against a real audio clock:
//   * snapping a timeline-time onto the composition grid,
//   * advancing one tick and catching up (late-drop) when we fall behind master,
//   * the post-rebase warmup hold while the master clock has not yet anchored,
//   * the end-of-stream stop condition.
// They live here, free of threads / sinks / the Compositor, so the loop stays a
// thin thread+present adapter (the ClipTimeMap pattern). Times are nanoseconds;
// a not-yet-anchored master clock is reported as a negative now.
#pragma once

#include <cstdint>

namespace avf {

// Quantise a timeline-time onto the composition grid (k * frame_dur). A
// non-positive time snaps to 0; a non-positive frame_dur (unknown) is a no-op.
[[nodiscard]] int64_t snap_to_grid(int64_t ns, int64_t frame_dur_ns) noexcept;

[[nodiscard]] int64_t clamp_to_timeline_grid(int64_t ns, int64_t dur_ns,
                                            int64_t frame_dur_ns) noexcept;

struct TickAdvance {
    int64_t tick_ns = 0;     // the next composition tick
    bool    dropped = false; // true iff we jumped forward to catch up to master
};

// Advance one composition tick from `cur_tick_ns`. Normally +frame_dur; but if
// the master clock (master_now_ns >= 0) has run more than late_drop_threshold_ns
// ahead of the new tick, snap the tick onto the grid at `now` instead of crawling
// through a backlog — keeping playback real-time. A negative master_now (clock
// not anchored yet) never drops.
[[nodiscard]] TickAdvance advance_tick(int64_t cur_tick_ns, int64_t frame_dur_ns,
                                       int64_t master_now_ns,
                                       int64_t late_drop_threshold_ns) noexcept;

struct WarmupGate {
    int64_t deadline_ns = -1;  // armed warmup deadline (carry back to caller)
    bool    hold        = false;  // true -> caller should wait, not advance
};

// The post-(re)anchor warmup hold. While audio is master but the master clock
// has not anchored yet (master_now_ns < 0), hold ticks for up to warmup_cap_ns
// (armed once on the first stalled poll via cur_deadline_ns == -1) so playback
// does not run ahead of a clock that is about to appear. Once the clock anchors
// (master_now_ns >= 0) or audio is not master, the gate disarms (deadline -1,
// no hold). mono_now_ns is a monotonic timestamp.
[[nodiscard]] WarmupGate warmup_gate(bool audio_master, int64_t master_now_ns,
                                     int64_t mono_now_ns, int64_t cur_deadline_ns,
                                     int64_t warmup_cap_ns) noexcept;

// Has playback reached the end? True iff every track is at EOS, the timeline has
// a known positive duration, and the tick has reached it.
[[nodiscard]] bool playback_at_eos(bool all_eos, int64_t tick_ns,
                                   int64_t dur_ns) noexcept;

// Can a paused track resume CONTIGUOUS forward play at `resume_ns` without a
// flush + re-seek (i.e. is it already "forward-primed" there)?
//
// True iff the source is parked forward-primed (its demux free-runs past the
// decoded frontier, so advance_next continues without a keyframe re-seek) AND the
// resume point falls inside the decoded run still resident in the pump ring
// [ring_min_ns, ring_max_ns] (± tolerance). This covers two shapes with one rule:
//   * freshly warmed — the ring collapses to ~one frame at the resume point;
//   * paused overshoot — preread carried the decode frontier PAST the pause point
//     while winding down, but the pause point's frames are still buffered in the
//     ring, so resume streams them from the ring then continues live.
// The second shape is why a plain `|frontier - resume| <= tol` check wrongly
// reports "not ready" after a pause (frontier sits ~0.5s ahead), forcing a
// needless flush + keyframe re-decode on play. An empty ring (min/max INT64_MIN)
// or a resume point outside the resident span (e.g. a backward seek the ring no
// longer covers) is not ready — the caller must warm. Times in ns.
[[nodiscard]] bool forward_resume_ready(bool forward_primed, int64_t ring_min_ns,
                                        int64_t ring_max_ns, int64_t resume_ns,
                                        int64_t tolerance_ns) noexcept;

}  // namespace avf
