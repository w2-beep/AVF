#include <gtest/gtest.h>

#include "avf/core/audio_mix_plan.h"

using avf::AudioMixInput;
using avf::AudioMixPlan;
using avf::ClockTime;
using avf::PlacedClipMap;
using avf::plan_audio_mix;

namespace {

constexpr int64_t kSec  = 1'000'000'000LL;
constexpr int     kRate = 48000;

// Helper: a clip placed at `start` whose source span/speed give a known
// timeline_end, plus the frames its render "produced".
AudioMixInput clip(const char* track, int64_t src_in, int64_t src_out, double speed,
                   int64_t start, int64_t produced) {
    return AudioMixInput{track,
                         PlacedClipMap(ClockTime(src_in), ClockTime(src_out), speed,
                                       ClockTime(start)),
                         produced};
}

}  // namespace

TEST(AudioMixPlan, SingleClipAtOriginNoSilence) {
    // 2s source @2x => 1s timeline at t=0; render produced 1s (48000 frames).
    const std::vector<AudioMixInput> in{clip("a", 0, 2 * kSec, 2.0, 0, 48000)};
    const AudioMixPlan p = plan_audio_mix(in, kRate);

    ASSERT_EQ(p.placements.size(), 1u);
    EXPECT_EQ(p.placements[0].track_index, 0);
    EXPECT_EQ(p.placements[0].dst_frame, 0);
    EXPECT_EQ(p.placements[0].frames, 48000);
    ASSERT_EQ(p.track_lengths.size(), 1u);
    EXPECT_EQ(p.track_lengths[0], 48000);
    EXPECT_EQ(p.total_frames, 48000);
}

TEST(AudioMixPlan, ContiguousClipsConcatenateDirectly) {
    // clip0 [0,10s) @2x produced 480000; clip1 [10s,16.666s) @3x produced 320000.
    // Contiguous (ts1 == te0) => clip1 sits directly after clip0, no silence.
    const std::vector<AudioMixInput> in{
        clip("a", 0, 20 * kSec, 2.0, 0, 480000),
        clip("a", 0, 20 * kSec, 3.0, 10 * kSec, 320000)};
    const AudioMixPlan p = plan_audio_mix(in, kRate);

    EXPECT_EQ(p.placements[0].dst_frame, 0);
    EXPECT_EQ(p.placements[1].dst_frame, 480000);  // no gap silence inserted
    EXPECT_EQ(p.placements[0].track_index, 0);
    EXPECT_EQ(p.placements[1].track_index, 0);
    EXPECT_EQ(p.track_lengths[0], 800000);
    EXPECT_EQ(p.total_frames, 800000);
}

TEST(AudioMixPlan, GapInsertsTimelineDerivedSilence) {
    // clip0 [0,1s) produced 48000; clip1 [2s,3s) produced 48000. 1s gap => 48000
    // silent frames before clip1.
    const std::vector<AudioMixInput> in{
        clip("a", 0, 1 * kSec, 1.0, 0, 48000),
        clip("a", 0, 1 * kSec, 1.0, 2 * kSec, 48000)};
    const AudioMixPlan p = plan_audio_mix(in, kRate);

    EXPECT_EQ(p.placements[0].dst_frame, 0);
    EXPECT_EQ(p.placements[1].dst_frame, 48000 + 48000);  // clip0 + 1s silence
    EXPECT_EQ(p.track_lengths[0], 48000 + 48000 + 48000);
}

TEST(AudioMixPlan, GapSilenceMeasuredFromTimelineEndNotProducedOffset) {
    // clip0 [0,1s) theoretical 48000 frames but render produced only 47000;
    // clip1 [2s,3s). The 1s gap is measured from clip0's timeline_end (1s), NOT
    // from where its (short) PCM ended — so silence stays 48000 frames while the
    // start offset follows the produced count. clip1.dst = 47000 + 48000.
    const std::vector<AudioMixInput> in{
        clip("a", 0, 1 * kSec, 1.0, 0, 47000),
        clip("a", 0, 1 * kSec, 1.0, 2 * kSec, 48000)};
    const AudioMixPlan p = plan_audio_mix(in, kRate);

    EXPECT_EQ(p.placements[0].dst_frame, 0);
    EXPECT_EQ(p.placements[1].dst_frame, 47000 + 48000);
    EXPECT_EQ(p.track_lengths[0], 47000 + 48000 + 48000);
}

TEST(AudioMixPlan, LeadingOffsetInsertsSilence) {
    // Single clip at t=1s: 1s of leading silence before its PCM.
    const std::vector<AudioMixInput> in{clip("a", 0, 1 * kSec, 1.0, 1 * kSec, 48000)};
    const AudioMixPlan p = plan_audio_mix(in, kRate);

    EXPECT_EQ(p.placements[0].dst_frame, 48000);
    EXPECT_EQ(p.track_lengths[0], 96000);
    EXPECT_EQ(p.total_frames, 96000);
}

TEST(AudioMixPlan, TwoTracksLengthsTotalAndSumOrder) {
    // Track "a" longer than track "b"; total = longest; track_index follows
    // sorted track_id ("a"=0, "b"=1) — the summation order.
    const std::vector<AudioMixInput> in{
        clip("b", 0, 10 * kSec, 1.0, 0, 320000),
        clip("a", 0, 10 * kSec, 1.0, 0, 800000)};
    const AudioMixPlan p = plan_audio_mix(in, kRate);

    // placements stay parallel to input: in[0] is "b" => track_index 1.
    EXPECT_EQ(p.placements[0].track_index, 1);
    EXPECT_EQ(p.placements[0].frames, 320000);
    EXPECT_EQ(p.placements[1].track_index, 0);
    EXPECT_EQ(p.placements[1].frames, 800000);
    ASSERT_EQ(p.track_lengths.size(), 2u);
    EXPECT_EQ(p.track_lengths[0], 800000);  // "a"
    EXPECT_EQ(p.track_lengths[1], 320000);  // "b"
    EXPECT_EQ(p.total_frames, 800000);
}

TEST(AudioMixPlan, ContiguousUsesProducedNotTheoreticalGrid) {
    // clip0 theoretical te=10s (480000 frames) but render produced 1 short.
    // The contiguous clip1 must sit at the PRODUCED offset (479999), NOT snap
    // back to the theoretical 480000 grid — this is what keeps a contiguous run
    // sample-exact vs a serial walk.
    const std::vector<AudioMixInput> in{
        clip("a", 0, 20 * kSec, 2.0, 0, 479999),
        clip("a", 0, 20 * kSec, 3.0, 10 * kSec, 320000)};
    const AudioMixPlan p = plan_audio_mix(in, kRate);

    EXPECT_EQ(p.placements[0].dst_frame, 0);
    EXPECT_EQ(p.placements[1].dst_frame, 479999);
    EXPECT_EQ(p.track_lengths[0], 479999 + 320000);
}

TEST(AudioMixPlan, UnsortedInputIsOrderedByTimelineStart) {
    // clip1 (t=10s) given BEFORE clip0 (t=0): plan still orders by timeline and
    // keeps placements parallel to input.
    const std::vector<AudioMixInput> in{
        clip("a", 0, 20 * kSec, 3.0, 10 * kSec, 320000),  // index 0 = later clip
        clip("a", 0, 20 * kSec, 2.0, 0, 480000)};         // index 1 = earlier clip
    const AudioMixPlan p = plan_audio_mix(in, kRate);

    EXPECT_EQ(p.placements[1].dst_frame, 0);       // earlier clip first
    EXPECT_EQ(p.placements[0].dst_frame, 480000);  // later clip after it
    EXPECT_EQ(p.track_lengths[0], 800000);
}

TEST(AudioMixPlan, EmptyInputYieldsEmptyPlan) {
    const AudioMixPlan p = plan_audio_mix({}, kRate);
    EXPECT_TRUE(p.placements.empty());
    EXPECT_TRUE(p.track_lengths.empty());
    EXPECT_EQ(p.total_frames, 0);
}
