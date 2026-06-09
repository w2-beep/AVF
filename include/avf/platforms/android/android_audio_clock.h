// AndroidAudioClock — Clock backed by an Oboe AudioStream's hardware
// timestamp. Use when the pipeline contains an AudioSink.
//
// now() returns CLOCK_MONOTONIC (so MediaCodec.releaseOutputBufferAtTime —
// which expects System.nanoTime() i.e. CLOCK_MONOTONIC — keeps working).
// The actual audio-mastering value is exposed via sync_anchor(): a fresh
// (system_ns, frame_pos, rate) sample lets a downstream sink (video) slew
// its base_time onto the audio device's frame counter. That is, the rate
// lock lives in the *consumer* (a PLL in the video sink), not in now().
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <atomic>
#include <cstdint>

#include "avf/system/clock.h"

namespace oboe { class AudioStream; }  // forward decl from oboe headers

namespace avf {
namespace android {

class AndroidAudioClock final : public Clock {
public:
    AndroidAudioClock();
    ~AndroidAudioClock() override;

    // The sink calls this when its Oboe stream is created / destroyed. The
    // clock keeps a non-owning pointer; the sink owns the stream lifetime.
    void attach_stream(oboe::AudioStream* stream) noexcept;
    void detach_stream() noexcept;

    // Forget the cached anchor. Call when the audio stream is paused or
    // otherwise stops producing fresh timestamps so a downstream PLL won't
    // keep slewing against stale data.
    void reset_anchor() noexcept;

    [[nodiscard]] ClockTime now() const noexcept override;
    ClockTime              wait_until(ClockTime target_time) override;
    [[nodiscard]] const std::string& name() const noexcept override;

    // Snapshot the latest (system_ns, frame_pos, sample_rate) from the
    // audio device. Returns false if no anchor has been captured yet (e.g.
    // before the stream starts, or after reset_anchor()).
    bool sync_anchor(int64_t* out_system_ns,
                     int64_t* out_frame_pos,
                     int32_t* out_sample_rate) const noexcept override;

private:
    [[nodiscard]] ClockTime monotonic_now_ns() const noexcept;
    // Side-effect: refresh anchor_* when getTimestamp returns OK.
    void refresh_anchor_if_running() const noexcept;

    std::atomic<oboe::AudioStream*> stream_{nullptr};
    // Cached anchor (frame_position, system_time_ns) from the most recent
    // successful timestamp query. Snapshotted via sync_anchor() for PLL use.
    mutable std::atomic<int64_t> anchor_system_ns_{0};
    mutable std::atomic<int64_t> anchor_frame_pos_{0};
    mutable std::atomic<int32_t> sample_rate_{48000};
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
