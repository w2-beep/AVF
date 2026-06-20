// Muxer interleave gating — the pure bounded-lead-window decision behind the
// A/V mux (ADR-0009 export lockstep mux).
//
// The mp4 muxer is multi-producer / single-writer: video and audio packets are
// enqueued from their encoders and one writer thread interleaves them by PTS.
// To keep the interleave ordered and the per-stream queues bounded, neither
// stream may run more than a lead window ahead of the other's last-written PTS.
// That single predicate is used in three places (the producer enqueue gate and
// both single-stream-has-packets writer branches); getting it subtly wrong
// either reorders the file or deadlocks one stream. It is pure integer math, so
// it lives here, host-testable, free of avformat / threading (the ClipTimeMap
// pattern). All times are microseconds; INT64_MIN means "nothing written yet".
#pragma once

#include <cstdint>

namespace avf {

// May a packet at `pkt_pts_us` be written/enqueued now without running too far
// ahead of the other stream? When the other stream is inactive (disabled or at
// EOS) there is nothing to interleave with, so it is always allowed; likewise
// when the other stream has written nothing yet (other_last_written_us ==
// INT64_MIN). Otherwise the packet must sit within `lead_window_us` of the other
// stream's last-written PTS.
[[nodiscard]] bool mux_within_lead_window(int64_t pkt_pts_us,
                                          int64_t other_last_written_us,
                                          bool other_active,
                                          int64_t lead_window_us) noexcept;

}  // namespace avf
