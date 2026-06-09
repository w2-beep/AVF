#include "avf/platforms/android/android_audio_src.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <oboe/Oboe.h>

#include <chrono>
#include <cstring>
#include <thread>

#include "avf/core/allocator.h"
#include "avf/core/buffer.h"
#include "avf/core/caps.h"
#include "avf/core/event.h"
#include "avf/core/logger.h"
#include "avf/core/memory.h"
#include "avf/core/structure.h"
#include "avf/platforms/android/types.h"

namespace avf {
namespace android {

const char* const TAG = "avf::android::AndroidAudioSrc";

class AndroidAudioSrc::CaptureBridge final : public oboe::AudioStreamCallback {
public:
    explicit CaptureBridge(AndroidAudioSrc* owner) : owner_(owner) {}

    oboe::DataCallbackResult onAudioReady(oboe::AudioStream* stream,
                                          void*              audio_data,
                                          int32_t            num_frames) override {
        const int32_t bpf = stream->getBytesPerFrame();
        const size_t  sz  = static_cast<size_t>(num_frames) * static_cast<size_t>(bpf);
        if (owner_->ring_) owner_->ring_->write(audio_data, sz);
        return oboe::DataCallbackResult::Continue;
    }

private:
    AndroidAudioSrc* owner_;
};

AndroidAudioSrc::AndroidAudioSrc(std::string name)
    : PushSrc(std::move(name)),
      bridge_(std::make_unique<CaptureBridge>(this)) {}

AndroidAudioSrc::~AndroidAudioSrc() {
    if (auto* s = stream_.exchange(nullptr)) {
        s->stop();
        s->close();
        delete s;
    }
}

Result<void> AndroidAudioSrc::start() {
    if (stream_.load(std::memory_order_acquire)) return ok();
    if (!ring_) {
        // Sized for ~250ms of audio at the configured rate.
        size_t bytes = static_cast<size_t>(sample_rate_) * channels_ * 2 / 4;
        // round up to power of two
        size_t cap = 1u << 12;
        while (cap < bytes) cap <<= 1;
        ring_ = std::make_unique<SpscByteRing>(cap);
    }

    oboe::AudioStreamBuilder b;
    b.setDirection(oboe::Direction::Input)
     ->setSharingMode(oboe::SharingMode::Exclusive)
     ->setPerformanceMode(oboe::PerformanceMode::LowLatency)
     ->setFormat(oboe::AudioFormat::I16)
     ->setSampleRate(sample_rate_)
     ->setChannelCount(channels_)
     ->setCallback(bridge_.get())
     ->setInputPreset(oboe::InputPreset::VoiceRecognition);

    oboe::AudioStream* raw = nullptr;
    if (b.openStream(&raw) != oboe::Result::OK || !raw) {
        AVF_ERROR(TAG, "Oboe input openStream failed");
        return fail(ErrorCode::Internal, "Oboe input openStream failed");
    }
    stream_.store(raw, std::memory_order_release);
    if (raw->requestStart() != oboe::Result::OK) {
        raw->close();
        delete raw;
        stream_.store(nullptr, std::memory_order_release);
        AVF_ERROR(TAG, "Oboe input requestStart failed");
        return fail(ErrorCode::Internal, "Oboe input requestStart failed");
    }
    return ok();
}

Result<void> AndroidAudioSrc::stop() {
    auto* s = stream_.exchange(nullptr, std::memory_order_acq_rel);
    if (s) {
        s->stop();
        s->close();
        delete s;
    }
    return ok();
}

StateChangeReturn AndroidAudioSrc::change_state_paused_to_playing() {
    // Push the caps event once so downstream knows the format.
    if (!emitted_caps_ && src_pad_) {
        Structure s("audio/x-raw");
        s.set("format",   Value(std::string("S16LE")));
        s.set("rate",     Value(static_cast<int64_t>(sample_rate_)));
        s.set("channels", Value(static_cast<int64_t>(channels_)));
        s.set("layout",   Value(std::string("interleaved")));
        src_pad_->set_current_caps(Caps::from_structure(std::move(s)));
        src_pad_->send_event(Event::make_caps(src_pad_->current_caps()));
        emitted_caps_ = true;
    }
    return StateChangeReturn::Success;
}

FlowReturn AndroidAudioSrc::create(BufferPtr* out_buffer) {
    if (!ring_ || !out_buffer) return FlowReturn::NotNegotiated;

    const size_t bytes_per_pkt =
        static_cast<size_t>(capture_frames_) * channels_ * 2;  // S16 = 2 bytes

    // Wait for enough data (up to 50ms).
    constexpr auto kTimeout = std::chrono::milliseconds(50);
    const auto deadline     = std::chrono::steady_clock::now() + kTimeout;
    while (ring_->readable() < bytes_per_pkt &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (ring_->readable() == 0) return FlowReturn::Ok;  // try again later

    const size_t n = std::min<size_t>(bytes_per_pkt, ring_->readable());
    auto buf = Buffer::create_allocated(n);
    if (!buf || buf->memory_count() == 0) return FlowReturn::Error;

    MapInfo info{};
    if (buf->memory_at(0)->map(MapMode::Write, &info) && info.data) {
        ring_->read(info.data, n);
        buf->memory_at(0)->unmap(&info);
    } else {
        return FlowReturn::Error;
    }

    // pts = relative time since start, computed from total bytes captured.
    static int64_t s_total_frames = 0;
    s_total_frames += static_cast<int64_t>(n / (channels_ * 2));
    buf->pts =
        ClockTime(s_total_frames * static_cast<int64_t>(1'000'000'000) / sample_rate_);
    *out_buffer = std::move(buf);
    return FlowReturn::Ok;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
