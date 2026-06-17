#include "avf/platforms/android/android_audio_encoder.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include <chrono>
#include <cstring>

#include "avf/core/allocator.h"
#include "avf/core/buffer.h"
#include "avf/core/caps.h"
#include "avf/core/event.h"
#include "avf/core/logger.h"
#include "avf/core/memory.h"
#include "avf/core/message.h"
#include "avf/core/structure.h"

namespace avf {
namespace android {

const char* const TAG = "avf::android::AndroidAudioEncoder";

namespace {

int64_t us_to_ns(int64_t us) noexcept { return us * 1000; }
int64_t ns_to_us(int64_t ns) noexcept { return ns / 1000; }

}  // namespace

struct AndroidAudioEncoder::AsyncBridge {
    static void on_input_avail(AMediaCodec*, void* ud, int32_t idx) {
        static_cast<AndroidAudioEncoder*>(ud)->on_input_available(idx);
    }
    static void on_output_avail(AMediaCodec*, void* ud, int32_t idx,
                                AMediaCodecBufferInfo* info) {
        if (info) static_cast<AndroidAudioEncoder*>(ud)->on_output_available(
            idx, info->presentationTimeUs, info->flags, info->size);
    }
    static void on_format_changed(AMediaCodec*, void*, AMediaFormat*) {}
    static void on_error(AMediaCodec*, void* ud, media_status_t err, int32_t,
                         const char*) {
        static_cast<AndroidAudioEncoder*>(ud)->on_codec_error(err);
    }
};

AndroidAudioEncoder::AndroidAudioEncoder(std::string name)
    : BaseEncoder(std::move(name)) {
    output_task_ = std::make_unique<Task>("aenc-out", [this] { output_loop_(); });
    // Plumb chain_fn so a graph can push S16 PCM in via the sink pad. ExportSession
    // also accepts feed_pcm() directly without going through the pad, but providing
    // the hook keeps the encoder a normal pipeline element.
    if (sink_pad_) {
        sink_pad_->set_chain_fn([](Pad* pad, BufferPtr buffer) -> FlowReturn {
            auto* self = static_cast<AndroidAudioEncoder*>(pad->owner());
            if (!self) return FlowReturn::Error;
            return self->handle_frame(buffer);
        });
        sink_pad_->set_event_fn([](Pad* pad, EventPtr event) -> bool {
            auto* self = static_cast<AndroidAudioEncoder*>(pad->owner());
            if (!self || !event) return false;
            switch (event->type()) {
                case EventType::Caps: {
                    auto rc = self->set_format(event->caps());
                    if (!rc) {
                        self->post_message(Message::make_error(self, rc.error()));
                        return false;
                    }
                    return true;
                }
                case EventType::Eos:
                    self->drain();
                    return true;
                default:
                    if (self->src_pad_) {
                        return self->src_pad_->send_event(std::move(event));
                    }
                    return true;
            }
        });
    }
}

AndroidAudioEncoder::~AndroidAudioEncoder() { destroy_codec(); }

Result<void> AndroidAudioEncoder::set_format(const CapsPtr& caps) {
    if (!caps || caps->is_empty()) {
        return fail(ErrorCode::InvalidArgument, "empty caps");
    }
    const auto& s = caps->structure_at(0);
    if (const auto* r = s.find("rate"); r && r->is<int64_t>()) {
        cfg_.sample_rate = static_cast<int32_t>(r->as<int64_t>());
    }
    if (const auto* c = s.find("channels"); c && c->is<int64_t>()) {
        cfg_.channels = static_cast<int32_t>(c->as<int64_t>());
    }
    return ok();
}

StateChangeReturn AndroidAudioEncoder::change_state_ready_to_paused() {
    if (!create_codec()) return StateChangeReturn::Failure;
    return StateChangeReturn::Success;
}

StateChangeReturn AndroidAudioEncoder::change_state_paused_to_playing() {
    return StateChangeReturn::Success;
}

StateChangeReturn AndroidAudioEncoder::change_state_paused_to_ready() {
    destroy_codec();
    return StateChangeReturn::Success;
}

FlowReturn AndroidAudioEncoder::handle_frame(const BufferPtr& raw) {
    if (!codec_ && !create_codec()) return FlowReturn::NotNegotiated;
    if (!raw || raw->memory_count() == 0) return FlowReturn::Ok;
    return feed_one_input(raw) ? FlowReturn::Ok : FlowReturn::Error;
}

Result<void> AndroidAudioEncoder::drain() {
    signal_end_of_stream();
    return ok();
}

void AndroidAudioEncoder::signal_end_of_stream() {
    if (!codec_) return;
    // Block (briefly) for a free input slot, then queue EOS. Mirrors the
    // AudioDecoder pattern — needed because async-callback mode forbids the
    // sync dequeueInputBuffer fallback used by the video encoder.
    int32_t idx = -1;
    {
        std::unique_lock<std::mutex> lk(input_lock_);
        input_cv_.wait_for(lk, std::chrono::milliseconds(500), [this] {
            return !pending_input_indices_.empty() ||
                   destroying_.load(std::memory_order_acquire);
        });
        if (destroying_.load(std::memory_order_acquire)) return;
        if (!pending_input_indices_.empty()) {
            idx = pending_input_indices_.front();
            pending_input_indices_.pop_front();
        }
    }
    if (idx < 0) {
        AVF_WARN(TAG, "signal_eos: no input buffer in 500ms; trailing samples "
                       "may be lost (forwarding EOS directly)");
        if (src_pad_) src_pad_->send_event(Event::make_eos());
        return;
    }
    AMediaCodec_queueInputBuffer(codec_, idx, 0, 0, 0,
                                 AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
}

bool AndroidAudioEncoder::feed_one_input(const BufferPtr& packet) {
    int32_t idx = -1;
    {
        std::unique_lock<std::mutex> lk(input_lock_);
        // Block until a slot is free or we're tearing down. The AAC encoder
        // accepts 1024-frame canonical blocks at ~21ms cadence — input slots
        // refill quickly, but if the muxer back-pressures (queue full / lead-
        // window guard) the slot drought IS the right back-pressure signal
        // here: dropping audio leaves audible glitches.
        uint64_t waits = 0;
        for (;;) {
            if (destroying_.load(std::memory_order_acquire)) return false;
            if (!pending_input_indices_.empty()) break;
            if (!input_cv_.wait_for(lk, std::chrono::milliseconds(200), [this] {
                    return destroying_.load(std::memory_order_acquire) ||
                           !pending_input_indices_.empty();
                })) {
                if (++waits % 25 == 0) {
                    AVF_INFO(TAG,
                             "aenc feed_one_input waiting on input buffer "
                             "(%llus, downstream paused/full?)",
                             (unsigned long long)(waits / 5));
                }
            }
        }
        idx = pending_input_indices_.front();
        pending_input_indices_.pop_front();
    }

    size_t   cap = 0;
    uint8_t* p   = AMediaCodec_getInputBuffer(codec_, idx, &cap);
    if (!p) return false;

    size_t written = 0;
    for (size_t i = 0; i < packet->memory_count() && written < cap; ++i) {
        auto& mem = packet->memory_at(i);
        if (!mem) continue;
        MapInfo info{};
        if (!const_cast<Memory*>(mem.get())->map(MapMode::Read, &info)) continue;
        const size_t n = std::min<size_t>(info.size, cap - written);
        std::memcpy(p + written, info.data, n);
        const_cast<Memory*>(mem.get())->unmap(&info);
        written += n;
    }
    const int64_t pts_us = packet->pts.is_valid()
                            ? ns_to_us(packet->pts.nanoseconds())
                            : 0;
    AMediaCodec_queueInputBuffer(codec_, idx, 0, written,
                                 static_cast<uint64_t>(pts_us), 0);
    return true;
}

void AndroidAudioEncoder::on_input_available(int32_t index) {
    {
        std::lock_guard<std::mutex> lk(input_lock_);
        pending_input_indices_.push_back(index);
    }
    input_cv_.notify_one();
}

void AndroidAudioEncoder::on_output_available(int32_t index, int64_t pts_us,
                                              uint32_t flags, int32_t size) {
    {
        std::lock_guard<std::mutex> lk(output_lock_);
        output_q_.push_back(OutputEvent{index, pts_us, flags, size});
    }
    output_cv_.notify_one();
}

void AndroidAudioEncoder::output_loop_() {
    OutputEvent ev;
    {
        std::unique_lock<std::mutex> lk(output_lock_);
        if (!output_cv_.wait_for(lk, std::chrono::milliseconds(50), [&] {
                return destroying_.load(std::memory_order_acquire) || !output_q_.empty();
            })) {
            return;
        }
        if (destroying_.load(std::memory_order_acquire) || output_q_.empty()) return;
        ev = output_q_.front();
        output_q_.pop_front();
    }
    process_output_(ev);
}

void AndroidAudioEncoder::process_output_(const OutputEvent& ev) {
    const bool eos    = (ev.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
    const bool config = (ev.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) != 0;

    if (ev.size > 0 && codec_) {
        size_t cap = 0;
        uint8_t* p = AMediaCodec_getOutputBuffer(codec_, ev.index, &cap);
        if (p && cap > 0) {
            const size_t n = std::min<size_t>(cap, static_cast<size_t>(ev.size));
            auto out = Buffer::create_allocated(n);
            if (out && out->memory_count() > 0) {
                MapInfo info{};
                if (out->memory_at(0)->map(MapMode::Write, &info) && info.data) {
                    std::memcpy(info.data, p, std::min<size_t>(info.size, n));
                    out->memory_at(0)->unmap(&info);
                }
                out->pts = ClockTime(us_to_ns(ev.pts_us));
                if (config) {
                    out->flags |= static_cast<uint32_t>(BufferFlag::HeaderConfig);
                } else {
                    // AAC has no I/B/P distinction — every access unit is independently
                    // decodable. Mark as KeyUnit so the muxer doesn't drop them.
                    out->flags |= static_cast<uint32_t>(BufferFlag::KeyUnit);
                }

                // Emit src caps once — AAC raw access units (mp4-style), no ADTS.
                if (!emitted_caps_ && src_pad_) {
                    Structure s("audio/mpeg");
                    s.set("mpegversion", Value(static_cast<int64_t>(4)));
                    s.set("rate",        Value(static_cast<int64_t>(cfg_.sample_rate)));
                    s.set("channels",    Value(static_cast<int64_t>(cfg_.channels)));
                    s.set("stream-format", Value(std::string("raw")));
                    src_pad_->set_current_caps(Caps::from_structure(std::move(s)));
                    src_pad_->send_event(Event::make_caps(src_pad_->current_caps()));
                    emitted_caps_ = true;
                }
                finish_packet(std::move(out));
            }
        }
    }

    if (codec_) AMediaCodec_releaseOutputBuffer(codec_, ev.index, /*render=*/false);

    if (eos) {
        AVF_INFO(TAG, "aenc output_loop: forwarding EOS event downstream");
        if (src_pad_) src_pad_->send_event(Event::make_eos());
    }
}

void AndroidAudioEncoder::on_codec_error(int32_t status) {
    AVF_ERROR(TAG, "AudioEncoder MediaCodec error: %d", status);
    post_message(Message::make_error(
        this, Error(ErrorCode::Internal, "audio encoder error")));
}

bool AndroidAudioEncoder::create_codec() {
    if (codec_) return true;
    AVF_INFO(TAG, "create_codec: mime=%s rate=%d ch=%d bitrate=%d",
             cfg_.mime.c_str(), cfg_.sample_rate, cfg_.channels, cfg_.bitrate_bps);
    codec_ = AMediaCodec_createEncoderByType(cfg_.mime.c_str());
    if (!codec_) {
        AVF_ERROR(TAG, "createEncoderByType(%s) failed", cfg_.mime.c_str());
        return false;
    }
    AMediaFormat* fmt = AMediaFormat_new();
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME,           cfg_.mime.c_str());
    AMediaFormat_setInt32 (fmt, AMEDIAFORMAT_KEY_SAMPLE_RATE,    cfg_.sample_rate);
    AMediaFormat_setInt32 (fmt, AMEDIAFORMAT_KEY_CHANNEL_COUNT,  cfg_.channels);
    AMediaFormat_setInt32 (fmt, AMEDIAFORMAT_KEY_BIT_RATE,       cfg_.bitrate_bps);
    AMediaFormat_setInt32 (fmt, AMEDIAFORMAT_KEY_AAC_PROFILE,    cfg_.aac_profile);
    // PCMEncoding=2 -> ENCODING_PCM_16BIT (matches our S16LE feed).
    AMediaFormat_setInt32 (fmt, AMEDIAFORMAT_KEY_PCM_ENCODING,   2);
    // Generous max input size to cover Mixer canonical block (1024 frames * 2ch * 2B = 4096).
    AMediaFormat_setInt32 (fmt, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, 16 * 1024);

    AMediaCodecOnAsyncNotifyCallback cb{
        &AsyncBridge::on_input_avail,
        &AsyncBridge::on_output_avail,
        &AsyncBridge::on_format_changed,
        &AsyncBridge::on_error,
    };
    AMediaCodec_setAsyncNotifyCallback(codec_, cb, this);

    if (AMediaCodec_configure(codec_, fmt, /*surface=*/nullptr, /*crypto=*/nullptr,
                              AMEDIACODEC_CONFIGURE_FLAG_ENCODE) != AMEDIA_OK) {
        AVF_ERROR(TAG, "audio encoder configure failed");
        AMediaFormat_delete(fmt);
        destroy_codec();
        return false;
    }
    AMediaFormat_delete(fmt);

    if (AMediaCodec_start(codec_) != AMEDIA_OK) {
        AVF_ERROR(TAG, "audio encoder start failed");
        destroy_codec();
        return false;
    }
    codec_started_.store(true, std::memory_order_release);
    destroying_.store(false, std::memory_order_release);

    if (output_task_) output_task_->start();
    return true;
}

void AndroidAudioEncoder::destroy_codec() {
    destroying_.store(true, std::memory_order_release);
    input_cv_.notify_all();
    output_cv_.notify_all();
    if (output_task_) output_task_->stop();
    {
        std::lock_guard<std::mutex> lk(output_lock_);
        output_q_.clear();
    }
    if (codec_) {
        if (codec_started_.load()) AMediaCodec_stop(codec_);
        AMediaCodec_delete(codec_);
        codec_ = nullptr;
        codec_started_.store(false, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lk(input_lock_);
        pending_input_indices_.clear();
    }
    emitted_caps_ = false;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
