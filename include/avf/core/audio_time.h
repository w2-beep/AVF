// Audio frame <-> nanosecond conversion — the pure arithmetic shared by every
// place that walks an audio timeline in canonical (interleaved) frames.
//
// A "frame" here is one sample per channel; conversion to/from wall-clock
// nanoseconds depends only on the sample rate. This was copy-pasted verbatim in
// audio_track_source / audio_track / mixer; centralising it removes the drift
// risk and makes the truncation semantics unit-testable on the host. Kept
// header-only and constexpr — it is leaf arithmetic with no dependencies.
#pragma once

#include <cstdint>

namespace avf {

// Nanoseconds spanned by `frames` audio frames at `rate` Hz. Truncates toward
// zero (matches integer division). `rate` must be > 0.
[[nodiscard]] constexpr int64_t frames_to_ns(int64_t frames, int rate) noexcept {
    return rate > 0 ? frames * 1'000'000'000LL / rate : 0;
}

// Audio frames spanned by `ns` nanoseconds at `rate` Hz. Truncates toward zero.
// `rate` must be > 0.
[[nodiscard]] constexpr int64_t ns_to_frames(int64_t ns, int rate) noexcept {
    return rate > 0 ? ns * static_cast<int64_t>(rate) / 1'000'000'000LL : 0;
}

}  // namespace avf
