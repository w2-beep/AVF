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
// NOTE (first integration): process() passes `in.pts` straight through to the
// output block. That ignores the algorithm's internal latency and the speed
// remap of the timeline, which is fine for feeding the device ring but NOT yet
// a correct media-clock mapping. Wiring speed into the master audio clock
// (editor.cc audio_loop) is a deliberate follow-up.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <memory>
#include <string>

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

    static constexpr double kMinSpeed = 0.25;
    static constexpr double kMaxSpeed = 4.0;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
