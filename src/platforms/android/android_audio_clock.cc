#include "avf/platforms/android/android_audio_clock.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <oboe/Oboe.h>

#include <chrono>
#include <thread>

namespace avf {
namespace android {

AndroidAudioClock::AndroidAudioClock() = default;
AndroidAudioClock::~AndroidAudioClock() = default;

void AndroidAudioClock::attach_stream(oboe::AudioStream* stream) noexcept {
    stream_.store(stream, std::memory_order_release);
    if (stream) {
        sample_rate_.store(stream->getSampleRate(), std::memory_order_release);
    }
    reset_anchor();
}

void AndroidAudioClock::detach_stream() noexcept {
    stream_.store(nullptr, std::memory_order_release);
    reset_anchor();
}

void AndroidAudioClock::reset_anchor() noexcept {
    anchor_system_ns_.store(0, std::memory_order_release);
    anchor_frame_pos_.store(0, std::memory_order_release);
}

ClockTime AndroidAudioClock::monotonic_now_ns() const noexcept {
    const auto since_epoch = std::chrono::steady_clock::now().time_since_epoch();
    return ClockTime(
        std::chrono::duration_cast<std::chrono::nanoseconds>(since_epoch).count());
}

void AndroidAudioClock::refresh_anchor_if_running() const noexcept {
    auto* stream = stream_.load(std::memory_order_acquire);
    if (!stream) return;
    int64_t frame_pos = 0;
    int64_t time_ns   = 0;
    if (stream->getTimestamp(CLOCK_MONOTONIC, &frame_pos, &time_ns) ==
        oboe::Result::OK) {
        anchor_system_ns_.store(time_ns, std::memory_order_release);
        anchor_frame_pos_.store(frame_pos, std::memory_order_release);
    }
}

ClockTime AndroidAudioClock::now() const noexcept {
    // Opportunistically refresh the anchor so sync_anchor() readers see
    // a fresh sample even if they didn't call us themselves. getTimestamp
    // is a non-blocking kernel timestamp read; cheap to call per render.
    refresh_anchor_if_running();
    // The pacing clock MUST be CLOCK_MONOTONIC because video sink feeds
    // its output into MediaCodec.releaseOutputBufferAtTime(idx, ns) which
    // interprets `ns` as System.nanoTime() == CLOCK_MONOTONIC. Rate-locking
    // to the audio device happens via sync_anchor() in the video sink PLL,
    // not by returning a non-monotonic value here.
    return monotonic_now_ns();
}

bool AndroidAudioClock::sync_anchor(int64_t* out_system_ns,
                                    int64_t* out_frame_pos,
                                    int32_t* out_sample_rate) const noexcept {
    refresh_anchor_if_running();
    const int64_t a_sys = anchor_system_ns_.load(std::memory_order_acquire);
    const int64_t a_pos = anchor_frame_pos_.load(std::memory_order_acquire);
    const int32_t rate  = sample_rate_.load(std::memory_order_acquire);
    if (a_sys == 0 || rate <= 0) return false;
    if (out_system_ns)   *out_system_ns   = a_sys;
    if (out_frame_pos)   *out_frame_pos   = a_pos;
    if (out_sample_rate) *out_sample_rate = rate;
    return true;
}

ClockTime AndroidAudioClock::wait_until(ClockTime target_time) {
    const ClockTime cur = now();
    if (target_time > cur) {
        const auto delta_ns = target_time.nanoseconds() - cur.nanoseconds();
        std::this_thread::sleep_for(std::chrono::nanoseconds(delta_ns));
    }
    return now();
}

const std::string& AndroidAudioClock::name() const noexcept {
    static const std::string n = "android-audio";
    return n;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
