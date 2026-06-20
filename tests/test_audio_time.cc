#include <gtest/gtest.h>

#include "avf/core/audio_time.h"

using avf::frames_to_ns;
using avf::ns_to_frames;

TEST(AudioTime, FramesToNsBasic) {
    // 48000 frames @ 48 kHz == exactly 1 second.
    EXPECT_EQ(frames_to_ns(48000, 48000), 1'000'000'000LL);
    EXPECT_EQ(frames_to_ns(0, 48000), 0);
    EXPECT_EQ(frames_to_ns(1024, 48000), 1024LL * 1'000'000'000LL / 48000);
}

TEST(AudioTime, NsToFramesBasic) {
    EXPECT_EQ(ns_to_frames(1'000'000'000LL, 48000), 48000);
    EXPECT_EQ(ns_to_frames(0, 48000), 0);
}

TEST(AudioTime, RoundTripWithinOneFrame) {
    // Both directions truncate, so frames->ns->frames can lose up to one frame
    // (e.g. 1 frame = 20833.33ns -> 20833ns -> 0 frames). It never overshoots.
    for (int64_t f : {1LL, 7LL, 1024LL, 96001LL}) {
        const int64_t rt = ns_to_frames(frames_to_ns(f, 48000), 48000);
        EXPECT_GE(rt, f - 1);
        EXPECT_LE(rt, f);
    }
}

TEST(AudioTime, TruncatesTowardZero) {
    // 1 frame @ 48 kHz = 20833.33ns -> truncates to 20833.
    EXPECT_EQ(frames_to_ns(1, 48000), 20833);
    // 20833ns is still < one whole frame (20833.33ns) -> 0 frames.
    EXPECT_EQ(ns_to_frames(20833, 48000), 0);
    // 20834ns crosses the one-frame boundary -> 1 frame.
    EXPECT_EQ(ns_to_frames(20834, 48000), 1);
}

TEST(AudioTime, NonDefaultRate) {
    EXPECT_EQ(frames_to_ns(44100, 44100), 1'000'000'000LL);
    EXPECT_EQ(ns_to_frames(1'000'000'000LL, 44100), 44100);
}

TEST(AudioTime, ZeroRateIsSafe) {
    EXPECT_EQ(frames_to_ns(1024, 0), 0);
    EXPECT_EQ(ns_to_frames(1'000'000'000LL, 0), 0);
}

TEST(AudioTime, ConstexprUsable) {
    constexpr int64_t ns = frames_to_ns(48000, 48000);
    static_assert(ns == 1'000'000'000LL, "frames_to_ns must be constexpr");
    EXPECT_EQ(ns, 1'000'000'000LL);
}
