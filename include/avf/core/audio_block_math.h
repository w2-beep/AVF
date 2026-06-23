// Audio block math — the pure per-block arithmetic of an AudioTrack: stretch
// pre-roll geometry, speed-scaled frame counts, clip-boundary trimming, and
// per-clip gain (ADR-0007 gain, ADR-0017 Speed).
//
// AudioTrack turns each decoded source block into a timeline-frame block: it
// primes the time-stretcher with a pre-roll region, scales silent blocks by
// Speed without the vocoder, trims the last block to the clip's timeline end,
// and applies per-clip gain. The frame counting and clamping there is small but
// load-bearing for A/V sync and was the source of off-by-a-block glitches. It
// lives here as pure functions (over the core/audio_time conversions), so the
// track stays a thin adapter and the math is host-testable. Frames are
// per-channel; nanoseconds are timeline-time.
#pragma once

#include <cstddef>
#include <cstdint>

namespace avf {

// Stretch pre-roll region for a clip whose output must align to source-time
// `p_ns`. The stretcher needs `preroll_frames` (L) source frames fed before P;
// when fewer than L real frames exist before P (clip near the source start) the
// front is silence-padded. Result: the real region is [real_start_ns, P) holding
// `real_frames` frames, preceded by `silence_pad` padding frames (real_frames +
// silence_pad == preroll_frames). `rate` is the audio sample rate (Hz).
struct AudioPrerollPlan {
    int64_t real_start_ns = 0;
    int64_t real_frames   = 0;
    int64_t silence_pad   = 0;
};
[[nodiscard]] AudioPrerollPlan audio_preroll_plan(int64_t p_ns,
                                                  int64_t preroll_frames,
                                                  int rate) noexcept;

// Output frame count for a block scaled by Speed without the vocoder (silent
// blocks): round(in_frames / speed), floored at 0. A speed <= 0 is treated as 1.
[[nodiscard]] int64_t audio_speed_scaled_frames(int64_t in_frames,
                                                double speed) noexcept;

// Trim a decoded block to a clip's remaining timeline frames. Emits
// min(block_frames, remaining); `ended` is true on source EOS or when the block
// reaches the clip's timeline end; `at_boundary` is true only for the latter
// (so the caller can snap the cursor exactly to the clip end). Negative
// remaining is clamped to 0.
struct AudioBlockTrim {
    int64_t frames      = 0;
    bool    ended       = false;
    bool    at_boundary = false;
};
[[nodiscard]] AudioBlockTrim audio_block_trim(int64_t block_frames,
                                              int64_t remaining_frames,
                                              bool src_eos) noexcept;

// Per-clip gain classification (ADR-0007). A muted clip (gain 0) is emitted as
// silence; unity gain copies samples verbatim; otherwise they are scaled.
[[nodiscard]] bool audio_gain_is_silent(float gain) noexcept;
[[nodiscard]] bool audio_gain_is_unity(float gain) noexcept;

// Scale `n` interleaved samples by `gain` from src into dst. The Mixer
// soft-limits after summing, so a gain > 1 here only erodes headroom.
void audio_apply_gain(const float* src, float* dst, size_t n,
                      float gain) noexcept;

// Scale `frames` interleaved frames (each `channels` samples) by a gain that
// ramps LINEARLY across the block — the per-block realisation of an animated
// Gain Property Curve (ADR-0033). It avoids the zipper step a per-block constant
// would leave at block edges. `gain0` is the gain at the FIRST frame; `gain1` is
// the gain one frame PAST the block's last (i.e. the next block's first), so
// frame f uses `gain0 + (gain1 - gain0) * f / frames` and adjacent blocks join
// seamlessly. `gain0 == gain1` is the constant case (≡ audio_apply_gain). A
// single frame uses `gain0`. Both channels of a frame share its gain.
void audio_apply_gain_ramp(const float* src, float* dst, size_t frames,
                           int channels, float gain0, float gain1) noexcept;

}  // namespace avf
