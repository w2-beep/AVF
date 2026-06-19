// AudioStretch — variable-speed (and optional pitch-shift) time-stretch over
// the canonical audio block format, backed by Signalsmith Stretch (MIT).
//
// The editing core's audio is canonical f32 INTERLEAVED (48 kHz / stereo,
// kAudioBlockFrames per block; see audio_track_source.h). Signalsmith Stretch
// works on per-channel PLANAR float buffers and decides the stretch ratio from
// the input/output sample counts handed to process(). This wrapper owns that
// impedance match: deinterleave -> process -> interleave, and turns a "speed"
// scalar into the right output length.
//
// Speed semantics: 1.0 = unchanged, 2.0 = twice as fast (output ≈ half the
// frames), 0.5 = half speed (output ≈ double). Pitch is preserved across speed
// changes; an independent semitone shift is also available.
//
// This is a pure DSP transform — NOT a pipeline Element and NOT thread-safe.
// Drive it from a single audio worker (the mix loop for preview, the audio
// worker for export), the same threading contract as Mixer / AudioTrackSource.
//
// Media clock (ADR-0017): per-clip Speed lives ENTIRELY inside the pull tree;
// the master audio clock (master_now_ns) is deliberately UNTOUCHED, so timeline
// media-time stays 1:1 with wall-clock. process() therefore passes `in.pts`
// straight through — AudioTrack (stamp_active) does the timeline accounting on
// the output frame count, and the algorithm's startup latency is cancelled at
// the source by pre-roll (prime), not by remapping pts here.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <memory>
#include <string>

#include "avf/core/clip_time_map.h"                     // ClipTimeMap::kMin/kMaxSpeed
#include "avf/platforms/android/audio_track_source.h"  // AudioBlock, kAudio*

namespace avf {
namespace android {

class AudioStretch {
public:
    explicit AudioStretch(std::string name);
    ~AudioStretch();

    AudioStretch(const AudioStretch&)            = delete;
    AudioStretch& operator=(const AudioStretch&) = delete;

    // Configure for the canonical mixing domain. Call once before the first
    // process(); (re)initialises the algorithm and clears buffered state.
    void open(int sample_rate = kAudioRate, int channels = kAudioChannels);
    void close();

    // Playback speed multiplier. Clamped to [kMinSpeed, kMaxSpeed]. Takes
    // effect on the next process() — no glitch, the algorithm is continuous.
    void                 set_speed(double speed) noexcept;
    [[nodiscard]] double speed() const noexcept;

    // Independent pitch shift in semitones (0 = none). Positive = higher.
    void set_pitch_semitones(double semitones) noexcept;

    // Stretch one canonical input block into `out`. out.frames ≈
    // round(in.frames / speed). A silent/empty input is fed as zeros (it still
    // advances the algorithm's internal timeline). `out.pts` is copied from
    // `in.pts` (see header note). At speed 1.0 with no pitch shift the output
    // is still routed through the algorithm (a few-ms latency), so callers that
    // want a true bypass should branch on speed==1.0 themselves.
    void process(const AudioBlock& in, AudioBlock& out);

    // Drain the algorithm's latency tail at end-of-stream. Call once after the
    // final process(); fills `out` with the remaining buffered frames (may be
    // empty). After flush() the instance should be reset() before reuse.
    void flush(AudioBlock& out);

    // Drop all buffered state (e.g. after a seek) without emitting output.
    void reset();

    // --- Pre-roll alignment (ADR-0017) ----------------------------------
    // A phase vocoder has startup latency: right after reset(), the first
    // process() output is delayed by ~outputLatency() frames, which shows up
    // as a constant audio-behind-video offset. Pre-roll removes it: feed the
    // source region that ENDS at the seek point (the trimmed-away pre-in
    // material), discard its warm-up output, and the next process() output is
    // aligned to the seek point. No clip content is dropped.
    //
    // preroll_frames(speed) is exactly how many SOURCE frames to hand prime():
    // the region [P - preroll_frames, P) for a seek point P. Caller silence-
    // pads the front when fewer real source frames exist (P near source start).
    [[nodiscard]] int64_t preroll_frames(double speed) const;

    // Prime the algorithm from `frames` interleaved source frames ending at the
    // desired output-start position, so the NEXT process() output aligns there.
    // Replaces reset() at a seek when pre-roll material is available. `frames`
    // should equal preroll_frames(speed); a non-positive count falls back to a
    // plain reset().
    void prime(const float* interleaved, int64_t frames, double speed);

    // Faithful range: reuse ClipTimeMap's authoring clamp (ADR-0017) verbatim
    // rather than redeclaring a literal, so AudioStretch can never drift tighter
    // than the model — were it to, audio stretch and video frame selection
    // (driven by the same Speed) would desync. The model layer (Editor::prepare)
    // is the single place that clamps authored Speed.
    static constexpr double kMinSpeed = ClipTimeMap::kMinSpeed;
    static constexpr double kMaxSpeed = ClipTimeMap::kMaxSpeed;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
