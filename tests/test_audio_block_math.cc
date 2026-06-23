#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

#include "avf/core/audio_block_math.h"

using avf::audio_apply_gain;
using avf::audio_apply_gain_ramp;
using avf::audio_block_trim;
using avf::audio_gain_is_silent;
using avf::audio_gain_is_unity;
using avf::audio_preroll_plan;
using avf::audio_speed_scaled_frames;

namespace {
constexpr int RATE = 48000;
}

// ---- gain ramp (ADR-0033) -------------------------------------------------

// Mono: frame f uses gain0 + (gain1-gain0)*f/frames, so a 0->1 ramp over 4
// frames is 0, 0.25, 0.5, 0.75 (the boundary value 1.0 belongs to the next block).
TEST(AudioApplyGainRamp, MonoLinearRampUsesFOverFrames) {
    std::vector<float> src(4, 1.0f);
    std::vector<float> dst(4, -1.0f);
    audio_apply_gain_ramp(src.data(), dst.data(), 4, /*channels=*/1, 0.0f, 1.0f);

    EXPECT_FLOAT_EQ(dst[0], 0.00f);
    EXPECT_FLOAT_EQ(dst[1], 0.25f);
    EXPECT_FLOAT_EQ(dst[2], 0.50f);
    EXPECT_FLOAT_EQ(dst[3], 0.75f);
}

// Stereo: both samples of one frame share that frame's gain.
TEST(AudioApplyGainRamp, StereoSharesPerFrameGain) {
    std::vector<float> src(4, 1.0f);  // 2 frames x 2ch
    std::vector<float> dst(4, -1.0f);
    audio_apply_gain_ramp(src.data(), dst.data(), 2, /*channels=*/2, 0.0f, 1.0f);

    EXPECT_FLOAT_EQ(dst[0], 0.0f);  // frame 0 L
    EXPECT_FLOAT_EQ(dst[1], 0.0f);  // frame 0 R
    EXPECT_FLOAT_EQ(dst[2], 0.5f);  // frame 1 L  (f/frames = 1/2)
    EXPECT_FLOAT_EQ(dst[3], 0.5f);  // frame 1 R
}

// gain0 == gain1 is the constant case, identical to audio_apply_gain.
TEST(AudioApplyGainRamp, EqualEndpointsIsConstant) {
    std::vector<float> src{1.0f, 1.0f, 1.0f};
    std::vector<float> dst(3, -1.0f);
    audio_apply_gain_ramp(src.data(), dst.data(), 3, /*channels=*/1, 0.5f, 0.5f);

    EXPECT_FLOAT_EQ(dst[0], 0.5f);
    EXPECT_FLOAT_EQ(dst[1], 0.5f);
    EXPECT_FLOAT_EQ(dst[2], 0.5f);
}

// A single frame takes gain0 (no division by frames-1 blowups).
TEST(AudioApplyGainRamp, SingleFrameUsesGain0) {
    std::vector<float> src{1.0f, 1.0f};
    std::vector<float> dst(2, -1.0f);
    audio_apply_gain_ramp(src.data(), dst.data(), 1, /*channels=*/2, 0.8f, 0.2f);

    EXPECT_FLOAT_EQ(dst[0], 0.8f);
    EXPECT_FLOAT_EQ(dst[1], 0.8f);
}

// ---- preroll plan ---------------------------------------------------------

TEST(AudioBlockMath, PrerollFullRealRegionWhenRoom) {
    // P at 1s, L = 4800 frames (100ms). 1s - 100ms = 900ms start, full real.
    auto p = audio_preroll_plan(1'000'000'000LL, 4800, RATE);
    EXPECT_EQ(p.real_start_ns, 900'000'000LL);
    EXPECT_EQ(p.real_frames, 4800);
    EXPECT_EQ(p.silence_pad, 0);
}

TEST(AudioBlockMath, PrerollSilencePadsNearStart) {
    // P at 50ms, L = 4800 (100ms). Only 50ms (2400 frames) of real audio
    // exists before P -> pad the other half.
    auto p = audio_preroll_plan(50'000'000LL, 4800, RATE);
    EXPECT_EQ(p.real_start_ns, 0);
    EXPECT_EQ(p.real_frames, 2400);
    EXPECT_EQ(p.silence_pad, 2400);
    EXPECT_EQ(p.real_frames + p.silence_pad, 4800);
}

TEST(AudioBlockMath, PrerollAtSourceStartIsAllSilence) {
    auto p = audio_preroll_plan(0, 4800, RATE);
    EXPECT_EQ(p.real_start_ns, 0);
    EXPECT_EQ(p.real_frames, 0);
    EXPECT_EQ(p.silence_pad, 4800);
}

// ---- speed-scaled frames --------------------------------------------------

TEST(AudioBlockMath, SpeedScaleDouble) {
    EXPECT_EQ(audio_speed_scaled_frames(1000, 2.0), 500);
}

TEST(AudioBlockMath, SpeedScaleHalf) {
    EXPECT_EQ(audio_speed_scaled_frames(1000, 0.5), 2000);
}

TEST(AudioBlockMath, SpeedScaleUnity) {
    EXPECT_EQ(audio_speed_scaled_frames(1000, 1.0), 1000);
}

TEST(AudioBlockMath, SpeedScaleNonPositiveIsUnity) {
    EXPECT_EQ(audio_speed_scaled_frames(1000, 0.0), 1000);
    EXPECT_EQ(audio_speed_scaled_frames(1000, -2.0), 1000);
}

// ---- block trim -----------------------------------------------------------

TEST(AudioBlockMath, TrimWithinClipNotEnded) {
    auto t = audio_block_trim(1024, 5000, /*src_eos=*/false);
    EXPECT_EQ(t.frames, 1024);
    EXPECT_FALSE(t.ended);
    EXPECT_FALSE(t.at_boundary);
}

TEST(AudioBlockMath, TrimAtBoundaryClampsAndEnds) {
    auto t = audio_block_trim(1024, 500, false);
    EXPECT_EQ(t.frames, 500);
    EXPECT_TRUE(t.ended);
    EXPECT_TRUE(t.at_boundary);
}

TEST(AudioBlockMath, TrimSrcEosEndsButNotBoundary) {
    auto t = audio_block_trim(500, 5000, /*src_eos=*/true);
    EXPECT_EQ(t.frames, 500);
    EXPECT_TRUE(t.ended);
    EXPECT_FALSE(t.at_boundary);
}

TEST(AudioBlockMath, TrimNegativeRemainingClampsToZero) {
    auto t = audio_block_trim(1024, -10, false);
    EXPECT_EQ(t.frames, 0);
    EXPECT_TRUE(t.ended);
    EXPECT_TRUE(t.at_boundary);
}

// ---- gain -----------------------------------------------------------------

TEST(AudioBlockMath, GainClassification) {
    EXPECT_TRUE(audio_gain_is_silent(0.0f));
    EXPECT_FALSE(audio_gain_is_silent(0.5f));
    EXPECT_TRUE(audio_gain_is_unity(1.0f));
    EXPECT_FALSE(audio_gain_is_unity(0.5f));
}

TEST(AudioBlockMath, ApplyGainScales) {
    const std::vector<float> src = {1.0f, -1.0f, 0.5f, -0.25f};
    std::vector<float> dst(src.size());
    audio_apply_gain(src.data(), dst.data(), src.size(), 0.5f);
    EXPECT_FLOAT_EQ(dst[0], 0.5f);
    EXPECT_FLOAT_EQ(dst[1], -0.5f);
    EXPECT_FLOAT_EQ(dst[2], 0.25f);
    EXPECT_FLOAT_EQ(dst[3], -0.125f);
}
