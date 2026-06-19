#include "avf/platforms/android/audio_stretch.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "avf/core/logger.h"
#include "signalsmith-stretch/signalsmith-stretch.h"

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::android::AudioStretch";
}  // namespace

struct AudioStretch::Impl {
    std::string name;

    signalsmith::stretch::SignalsmithStretch<float> stretch;

    int    sample_rate = kAudioRate;
    int    channels    = kAudioChannels;
    double speed       = 1.0;
    double semitones   = 0.0;
    bool   opened      = false;

    // Planar scratch (one vector per channel) + the pointer arrays the
    // Signalsmith API indexes as [channel][frame]. Reused across calls.
    std::vector<std::vector<float>> in_planar;
    std::vector<std::vector<float>> out_planar;
    std::vector<float*>             in_ptrs;
    std::vector<float*>             out_ptrs;

    explicit Impl(std::string n) : name(std::move(n)) {}

    void ensure_planar(int64_t in_frames, int64_t out_frames) {
        in_planar.resize(static_cast<size_t>(channels));
        out_planar.resize(static_cast<size_t>(channels));
        in_ptrs.resize(static_cast<size_t>(channels));
        out_ptrs.resize(static_cast<size_t>(channels));
        for (int c = 0; c < channels; ++c) {
            in_planar[c].assign(static_cast<size_t>(std::max<int64_t>(in_frames, 0)),
                                0.0f);
            out_planar[c].resize(static_cast<size_t>(std::max<int64_t>(out_frames, 0)));
            in_ptrs[c]  = in_planar[c].data();
            out_ptrs[c] = out_planar[c].data();
        }
    }

    void interleave_out(int64_t out_frames, AudioBlock& out) {
        out.frames = out_frames;
        out.silent = false;
        if (out_frames <= 0) {
            out.samples.clear();
            return;
        }
        out.samples.resize(static_cast<size_t>(out_frames) *
                           static_cast<size_t>(channels));
        for (int64_t i = 0; i < out_frames; ++i) {
            for (int c = 0; c < channels; ++c) {
                out.samples[static_cast<size_t>(i) * channels + c] =
                    out_planar[c][static_cast<size_t>(i)];
            }
        }
    }
};

AudioStretch::AudioStretch(std::string name)
    : impl_(std::make_unique<Impl>(std::move(name))) {}

AudioStretch::~AudioStretch() = default;

void AudioStretch::open(int sample_rate, int channels) {
    impl_->sample_rate = sample_rate > 0 ? sample_rate : kAudioRate;
    impl_->channels    = channels > 0 ? channels : kAudioChannels;
    impl_->stretch.presetDefault(impl_->channels,
                                 static_cast<float>(impl_->sample_rate));
    impl_->stretch.setTransposeSemitones(static_cast<float>(impl_->semitones));
    impl_->stretch.reset();
    impl_->opened = true;
    AVF_INFO(TAG, "[%s] open: %d Hz / %d ch, speed=%.3f semitones=%.2f",
             impl_->name.c_str(), impl_->sample_rate, impl_->channels,
             impl_->speed, impl_->semitones);
}

void AudioStretch::close() { impl_->opened = false; }

void AudioStretch::set_speed(double speed) noexcept {
    impl_->speed = std::clamp(speed, kMinSpeed, kMaxSpeed);
}

double AudioStretch::speed() const noexcept { return impl_->speed; }

void AudioStretch::set_pitch_semitones(double semitones) noexcept {
    impl_->semitones = semitones;
    if (impl_->opened) {
        impl_->stretch.setTransposeSemitones(static_cast<float>(semitones));
    }
}

void AudioStretch::process(const AudioBlock& in, AudioBlock& out) {
    if (!impl_->opened) open(impl_->sample_rate, impl_->channels);

    const int64_t in_frames = in.frames;
    if (in_frames <= 0) {
        out.samples.clear();
        out.frames = 0;
        out.silent = in.silent;
        out.pts    = in.pts;
        return;
    }

    // Output length is the input scaled by 1/speed: faster playback ⇒ fewer
    // output frames. Round to the nearest frame; cumulative rounding drift is
    // absorbed by the algorithm (it tracks its own internal position).
    const int64_t out_frames =
        std::max<int64_t>(0, std::lround(static_cast<double>(in_frames) / impl_->speed));

    impl_->ensure_planar(in_frames, out_frames);

    // Deinterleave (silent/empty input stays as the zero-filled scratch).
    if (!in.silent && !in.samples.empty()) {
        const int    ch  = impl_->channels;
        const size_t have = in.samples.size();
        for (int64_t i = 0; i < in_frames; ++i) {
            for (int c = 0; c < ch; ++c) {
                const size_t idx = static_cast<size_t>(i) * ch + c;
                impl_->in_planar[c][static_cast<size_t>(i)] =
                    idx < have ? in.samples[idx] : 0.0f;
            }
        }
    }

    impl_->stretch.process(impl_->in_ptrs.data(), static_cast<int>(in_frames),
                           impl_->out_ptrs.data(), static_cast<int>(out_frames));

    impl_->interleave_out(out_frames, out);
    // pts passes through unchanged: per ADR-0017 the stretch lives inside the
    // pull tree and the master audio clock is untouched, so timeline-time stays
    // 1:1 with wall-clock. AudioTrack (stamp_active) owns timeline accounting on
    // the output frame count; the algorithm's startup latency is removed at the
    // source by pre-roll (prime), not by a pts shift here.
    out.pts = in.pts;
}

void AudioStretch::flush(AudioBlock& out) {
    if (!impl_->opened) {
        out.samples.clear();
        out.frames = 0;
        return;
    }
    const int64_t tail = std::max<int64_t>(0, impl_->stretch.outputLatency());
    if (tail == 0) {
        out.samples.clear();
        out.frames = 0;
        out.silent = false;
        return;
    }
    impl_->ensure_planar(0, tail);
    impl_->stretch.flush(impl_->out_ptrs.data(), static_cast<int>(tail));
    impl_->interleave_out(tail, out);
    out.pts = kClockTimeNone;
}

void AudioStretch::reset() {
    if (impl_->opened) impl_->stretch.reset();
}

int64_t AudioStretch::preroll_frames(double speed) const {
    if (!impl_->opened) return 0;
    const double s = std::clamp(speed, kMinSpeed, kMaxSpeed);
    const int n = impl_->stretch.outputSeekLength(static_cast<float>(s));
    return n > 0 ? static_cast<int64_t>(n) : 0;
}

void AudioStretch::prime(const float* interleaved, int64_t frames, double speed) {
    if (!impl_->opened) open(impl_->sample_rate, impl_->channels);
    impl_->speed = std::clamp(speed, kMinSpeed, kMaxSpeed);

    if (frames <= 0 || interleaved == nullptr) {
        impl_->stretch.reset();
        return;
    }

    impl_->ensure_planar(frames, 0);
    const int ch = impl_->channels;
    for (int64_t i = 0; i < frames; ++i) {
        for (int c = 0; c < ch; ++c) {
            impl_->in_planar[c][static_cast<size_t>(i)] =
                interleaved[static_cast<size_t>(i) * ch + c];
        }
    }

    // outputSeek() infers the stretch ratio from `frames` (it must equal
    // outputSeekLength(speed)) and primes internal state so the next process()
    // output is aligned to the seek point — no separate reset() needed.
    impl_->stretch.outputSeek(impl_->in_ptrs.data(), static_cast<int>(frames));
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
