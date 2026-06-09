// AndroidAudioSrc — captures S16 PCM from the microphone via Oboe (input
// stream). Acts as a PushSrc: a dedicated task pulls audio_data from the
// Oboe input stream and pushes a Buffer downstream.
//
// Emits caps:
//     audio/x-raw, format=S16LE, rate=<int>, channels=<int>, layout=interleaved
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <atomic>
#include <memory>

#include "avf/base/push_src.h"
#include "avf/platforms/android/ring_buffer.h"
#include "avf/platforms/android/types.h"

namespace oboe { class AudioStream; }

namespace avf {
namespace android {

class AndroidAudioSrc final : public PushSrc {
public:
    explicit AndroidAudioSrc(std::string name);
    ~AndroidAudioSrc() override;

    void set_format(int32_t sample_rate, int32_t channels) noexcept {
        sample_rate_ = sample_rate;
        channels_    = channels;
    }
    void set_buffer_frames(int32_t frames) noexcept { capture_frames_ = frames; }

protected:
    FlowReturn create(BufferPtr* out_buffer) override;

    Result<void> start() override;
    Result<void> stop()  override;

    StateChangeReturn change_state_paused_to_playing() override;

private:
    class CaptureBridge;
    std::unique_ptr<CaptureBridge>      bridge_;
    std::unique_ptr<SpscByteRing>       ring_;
    std::atomic<oboe::AudioStream*>     stream_{nullptr};

    int32_t sample_rate_    = 48000;
    int32_t channels_       = 1;
    int32_t capture_frames_ = 480;   // 10 ms @ 48k mono
    bool    emitted_caps_   = false;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
