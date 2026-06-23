#include "avf/core/audio_block_math.h"

#include <algorithm>
#include <cmath>

#include "avf/core/audio_time.h"

namespace avf {

AudioPrerollPlan audio_preroll_plan(int64_t p_ns, int64_t preroll_frames,
                                    int rate) noexcept {
    AudioPrerollPlan plan;
    int64_t real_start = p_ns - frames_to_ns(preroll_frames, rate);
    if (real_start < 0) real_start = 0;
    int64_t real_frames = ns_to_frames(p_ns - real_start, rate);
    if (real_frames > preroll_frames) real_frames = preroll_frames;
    if (real_frames < 0) real_frames = 0;
    plan.real_start_ns = real_start;
    plan.real_frames   = real_frames;
    plan.silence_pad   = preroll_frames - real_frames;
    return plan;
}

int64_t audio_speed_scaled_frames(int64_t in_frames, double speed) noexcept {
    const double sp = speed > 0.0 ? speed : 1.0;
    return std::max<int64_t>(0, std::lround(in_frames / sp));
}

AudioBlockTrim audio_block_trim(int64_t block_frames, int64_t remaining_frames,
                                bool src_eos) noexcept {
    if (remaining_frames < 0) remaining_frames = 0;
    AudioBlockTrim t;
    t.frames = block_frames;
    t.ended  = src_eos;
    if (block_frames >= remaining_frames) {
        t.frames      = remaining_frames;
        t.ended       = true;
        t.at_boundary = true;
    }
    return t;
}

bool audio_gain_is_silent(float gain) noexcept { return gain == 0.0f; }
bool audio_gain_is_unity(float gain) noexcept { return gain == 1.0f; }

void audio_apply_gain_ramp(const float* src, float* dst, size_t frames,
                           int channels, float gain0, float gain1) noexcept {
    if (frames == 0 || channels <= 0) return;
    const float  step = (gain1 - gain0) / static_cast<float>(frames);
    const size_t ch   = static_cast<size_t>(channels);
    for (size_t f = 0; f < frames; ++f) {
        const float g = gain0 + step * static_cast<float>(f);
        const size_t base = f * ch;
        for (size_t c = 0; c < ch; ++c) dst[base + c] = src[base + c] * g;
    }
}

void audio_apply_gain(const float* src, float* dst, size_t n,
                      float gain) noexcept {
    for (size_t i = 0; i < n; ++i) dst[i] = src[i] * gain;
}

}  // namespace avf
