#include "avf/core/still_clip.h"

#include <gtest/gtest.h>

#include "avf/core/clock_time.h"

using namespace avf;

TEST(StillClip, StillSpanValidRequiresPositiveDuration) {
    EXPECT_TRUE(still_span_is_valid(ClockTime(1)));
    EXPECT_TRUE(still_span_is_valid(ClockTime(2000)));
    EXPECT_FALSE(still_span_is_valid(ClockTime(0)));       // zero is not a still
    EXPECT_FALSE(still_span_is_valid(kClockTimeNone));     // invalid is not a still
}

TEST(StillClip, AudioSilentWhenStill) {
    // A Freeze/Text still is silent regardless of whether it has an audio source.
    EXPECT_TRUE(audio_clip_is_silent(ClockTime(2000), /*has_audio_source=*/true));
    EXPECT_TRUE(audio_clip_is_silent(ClockTime(2000), /*has_audio_source=*/false));
}

TEST(StillClip, AudioSilentWhenNoSource) {
    // A visual-only clip (e.g. an Image Clip) with no still_duration but no audio
    // source is still silent.
    EXPECT_TRUE(audio_clip_is_silent(kClockTimeNone, /*has_audio_source=*/false));
    EXPECT_TRUE(audio_clip_is_silent(ClockTime(0), /*has_audio_source=*/false));
}

TEST(StillClip, AudioNotSilentForOrdinaryDecodedClip) {
    // A normal clip: has an audio source, no stored still duration → audible.
    EXPECT_FALSE(audio_clip_is_silent(kClockTimeNone, /*has_audio_source=*/true));
    EXPECT_FALSE(audio_clip_is_silent(ClockTime(0), /*has_audio_source=*/true));
}
