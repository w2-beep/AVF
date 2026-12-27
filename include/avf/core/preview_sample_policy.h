// Preview per-track frame-source policy — how the Compositor decides, for each
// track on each composition tick, whether to show the pump's decoded ring frame
// (exact), a Scrub-Cache proxy, the previous frame (hold-last), or black
// (ADR-0011 producer/consumer, ADR-0013 proxy convergence, ADR-0017 speed).
//
// The Compositor samples each track's pump and then chooses a source. That
// choice is a pure function of a handful of booleans + a timeline distance; the
// subtle part — when a non-bracketed frame still counts as "live exact" (slow-mo
// vs. underrun vs. EOS hold) — is exactly the kind of thing that regresses
// silently. It lives here, free of GL / CachedFrame, so the Compositor stays a
// thin adapter that just maps the decision onto textures. Timestamps are ns; a
// frame with no valid pts is INT64_MIN.
#pragma once

#include <cstdint>

namespace avf {

// Absolute timeline distance between a tick time and a sampled frame's pts.
// INT64_MAX when the frame has no valid pts (frame_pts_ns == INT64_MIN).
[[nodiscard]] int64_t preview_pts_distance(int64_t t_ns,
                                           int64_t frame_pts_ns) noexcept;

// Is the pump's sampled frame the live, exact frame to show at t? True iff a
// frame was returned AND any of:
//   * bracketed — t falls inside the decoded ring's covered span (exact at any
//     Speed; slow-mo frames sit far apart yet are still exact),
//   * reached_eos — the newest frame is the genuine final frame, a valid
//     zero-order hold for any t beyond it (not an underrun),
//   * distance_ns <= tolerance_ns — the leading-edge frame is close enough to
//     count as live rather than an underrun (underrun grace).
[[nodiscard]] bool preview_is_exact(bool got, bool bracketed, bool reached_eos,
                                    int64_t distance_ns,
                                    int64_t tolerance_ns) noexcept;

// Fallback source when the sampled frame is NOT exact, in priority order:
// a Scrub-Cache proxy if one exists at the seeked position, else the previous
// exact frame (hold-last), else whatever the pump returned even if stale
// (cold-accept, avoids a black flash at cold start), else black. Proxy wins over
// hold-last so an interactive seek always shows SOMETHING at the target position
// immediately (a low-res proxy that then converges to exact via a frame-ready
// repaint, ADR-0013 R2) rather than freezing on the previous position's frame —
// smoothness/responsiveness during scrub is the priority.
enum class PreviewFallback { kProxy, kHoldLast, kColdAccept, kBlack };

[[nodiscard]] PreviewFallback preview_fallback(bool proxy_available,
                                               bool has_last, bool got) noexcept;

[[nodiscard]] PreviewFallback preview_fallback_closer(
bool proxy_available, int64_t proxy_distance_ns,
bool has_last, int64_t last_distance_ns,
bool got, int64_t pump_distance_ns) noexcept;

}  // namespace avf
