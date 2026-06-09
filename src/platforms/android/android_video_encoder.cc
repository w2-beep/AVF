#include "avf/platforms/android/android_video_encoder.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <android/native_window.h>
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

const char* const TAG = "avf::android::AndroidVideoEncoder";

namespace {

int64_t us_to_ns(int64_t us) noexcept { return us * 1000; }
int64_t ns_to_us(int64_t ns) noexcept { return ns / 1000; }

}  // namespace

struct AndroidVideoEncoder::AsyncBridge {
    static void on_input_avail(AMediaCodec*, void* ud, int32_t idx) {
        static_cast<AndroidVideoEncoder*>(ud)->on_input_available(idx);
    }
    static void on_output_avail(AMediaCodec*, void* ud, int32_t idx,
                                AMediaCodecBufferInfo* info) {
        if (info) static_cast<AndroidVideoEncoder*>(ud)->on_output_available(
            idx, info->presentationTimeUs, info->flags, info->size);
    }
    static void on_format_changed(AMediaCodec*, void*, AMediaFormat*) {}
    static void on_error(AMediaCodec*, void* ud, media_status_t err, int32_t, const char*) {
        static_cast<AndroidVideoEncoder*>(ud)->on_codec_error(err);
    }
};

AndroidVideoEncoder::AndroidVideoEncoder(std::string name)
    : BaseEncoder(std::move(name)) {
    output_task_ = std::make_unique<Task>("venc-out", [this] { output_loop_(); });
}

AndroidVideoEncoder::~AndroidVideoEncoder() { destroy_codec(); }

Result<void> AndroidVideoEncoder::set_format(const CapsPtr& caps) {
    if (!caps || caps->is_empty()) {
        return fail(ErrorCode::InvalidArgument, "empty caps");
    }
    const auto& s = caps->structure_at(0);
    if (const auto* w = s.find("width"))    cfg_.width  = static_cast<int32_t>(w->as<int64_t>());
    if (const auto* h = s.find("height"))   cfg_.height = static_cast<int32_t>(h->as<int64_t>());
    return ok();
}

StateChangeReturn AndroidVideoEncoder::change_state_ready_to_paused() {
    if (!create_codec()) return StateChangeReturn::Failure;
    return StateChangeReturn::Success;
}

StateChangeReturn AndroidVideoEncoder::change_state_paused_to_playing() {
    return StateChangeReturn::Success;
}

StateChangeReturn AndroidVideoEncoder::change_state_paused_to_ready() {
    destroy_codec();
    return StateChangeReturn::Success;
}

FlowReturn AndroidVideoEncoder::handle_frame(const BufferPtr& raw) {
    if (mode_ == VideoEncoderInputMode::Surface) {
        // Surface mode: frames are pushed onto our input_surface by an
        // upstream producer (camera, screen capture). chain_fn shouldn't see
        // pixel buffers here. We accept them silently to be lenient.
        (void)raw;
        return FlowReturn::Ok;
    }
    if (!codec_) return FlowReturn::NotNegotiated;
    return feed_one_input(raw) ? FlowReturn::Ok : FlowReturn::Error;
}

Result<void> AndroidVideoEncoder::drain() {
    signal_end_of_stream();
    return ok();
}

void AndroidVideoEncoder::signal_end_of_stream() {
    if (!codec_) return;
    if (mode_ == VideoEncoderInputMode::Surface) {
        AMediaCodec_signalEndOfInputStream(codec_);
        return;
    }
    int32_t idx = -1;
    {
        std::lock_guard<std::mutex> lk(input_lock_);
        if (!pending_input_indices_.empty()) {
            idx = pending_input_indices_.front();
            pending_input_indices_.pop_front();
        }
    }
    if (idx < 0) idx = AMediaCodec_dequeueInputBuffer(codec_, 10'000);
    if (idx >= 0) {
        AMediaCodec_queueInputBuffer(codec_, idx, 0, 0, 0,
                                     AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
    }
}

bool AndroidVideoEncoder::feed_one_input(const BufferPtr& packet) {
    int32_t idx = -1;
    {
        std::lock_guard<std::mutex> lk(input_lock_);
        if (!pending_input_indices_.empty()) {
            idx = pending_input_indices_.front();
            pending_input_indices_.pop_front();
        }
    }
    if (idx < 0) {
        idx = AMediaCodec_dequeueInputBuffer(codec_, 10'000);
        if (idx < 0) return false;
    }
    size_t cap = 0;
    uint8_t* p = AMediaCodec_getInputBuffer(codec_, idx, &cap);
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

void AndroidVideoEncoder::on_input_available(int32_t index) {
    std::lock_guard<std::mutex> lk(input_lock_);
    pending_input_indices_.push_back(index);
}

// PURE NOTIFICATION. Runs on MediaCodec's ALooper: only record the event and
// wake output_task_. No getOutputBuffer/copy, no finish_packet, no release —
// see the callback-thread rule. All of that happens on output_task_.
void AndroidVideoEncoder::on_output_available(int32_t index, int64_t pts_us,
                                              uint32_t flags, int32_t size) {
    {
        std::lock_guard<std::mutex> lk(output_lock_);
        output_q_.push_back(OutputEvent{index, pts_us, flags, size});
    }
    output_cv_.notify_one();
}

// Drains one encoded-output notification on output_task_ (the encoder's src-pad
// streaming thread). ALL NALU copy-out, downstream push, and slot release
// happen here — never on the codec ALooper.
void AndroidVideoEncoder::output_loop_() {
    OutputEvent ev;
    {
        std::unique_lock<std::mutex> lk(output_lock_);
        // Bounded wait so the loop periodically returns and Task::run() can
        // observe a Stopped state (stop() notifies the Task cv, not this one).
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

void AndroidVideoEncoder::process_output_(const OutputEvent& ev) {
    const bool eos    = (ev.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
    const bool config = (ev.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) != 0;
    const bool key    = (ev.flags & AMEDIACODEC_BUFFER_FLAG_KEY_FRAME) != 0;

    // Copy the encoded NALUs out BEFORE releasing the slot.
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
                if (config)
                    out->flags |= static_cast<uint32_t>(BufferFlag::HeaderConfig);
                if (key)
                    out->flags |= static_cast<uint32_t>(BufferFlag::KeyUnit);
                else
                    out->flags |= static_cast<uint32_t>(BufferFlag::Delta);
                finish_packet(std::move(out));
            }
        }
    }

    // Release the codec slot off the ALooper (data already copied out).
    if (codec_) AMediaCodec_releaseOutputBuffer(codec_, ev.index, /*render=*/false);

    if (eos && src_pad_) src_pad_->send_event(Event::make_eos());
}

void AndroidVideoEncoder::on_codec_error(int32_t status) {
    AVF_ERROR(TAG, "VideoEncoder MediaCodec error: %d", status);
    post_message(Message::make_error(
        this, Error(ErrorCode::Internal, "video encoder error")));
}

bool AndroidVideoEncoder::create_codec() {
    if (codec_) return true;
    codec_ = AMediaCodec_createEncoderByType(cfg_.mime.c_str());
    if (!codec_) {
        AVF_ERROR(TAG, "createEncoderByType(%s) failed", cfg_.mime.c_str());
        return false;
    }
    AMediaFormat* fmt = AMediaFormat_new();
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME,                cfg_.mime.c_str());
    AMediaFormat_setInt32(fmt,  AMEDIAFORMAT_KEY_WIDTH,                cfg_.width);
    AMediaFormat_setInt32(fmt,  AMEDIAFORMAT_KEY_HEIGHT,               cfg_.height);
    AMediaFormat_setInt32(fmt,  AMEDIAFORMAT_KEY_BIT_RATE,             cfg_.bitrate_bps);
    AMediaFormat_setInt32(fmt,  AMEDIAFORMAT_KEY_FRAME_RATE,           cfg_.framerate);
    AMediaFormat_setInt32(fmt,  AMEDIAFORMAT_KEY_I_FRAME_INTERVAL,     cfg_.i_frame_interval);
    AMediaFormat_setInt32(fmt,  AMEDIAFORMAT_KEY_COLOR_FORMAT,
                          mode_ == VideoEncoderInputMode::Surface
                              ? 0x7F000789   // COLOR_FormatSurface
                              : 0x00000015); // COLOR_FormatYUV420SemiPlanar (NV12)

    AMediaCodecOnAsyncNotifyCallback cb{
        &AsyncBridge::on_input_avail,
        &AsyncBridge::on_output_avail,
        &AsyncBridge::on_format_changed,
        &AsyncBridge::on_error,
    };
    AMediaCodec_setAsyncNotifyCallback(codec_, cb, this);

    if (AMediaCodec_configure(codec_, fmt, /*surface=*/nullptr, /*crypto=*/nullptr,
                              AMEDIACODEC_CONFIGURE_FLAG_ENCODE) != AMEDIA_OK) {
        AVF_ERROR(TAG, "encoder configure failed");
        AMediaFormat_delete(fmt);
        destroy_codec();
        return false;
    }
    AMediaFormat_delete(fmt);

    if (mode_ == VideoEncoderInputMode::Surface) {
        if (AMediaCodec_createInputSurface(codec_, &input_surface_) != AMEDIA_OK) {
            AVF_ERROR(TAG, "createInputSurface failed");
            destroy_codec();
            return false;
        }
    }

    if (AMediaCodec_start(codec_) != AMEDIA_OK) {
        AVF_ERROR(TAG, "encoder start failed");
        destroy_codec();
        return false;
    }
    codec_started_.store(true, std::memory_order_release);
    destroying_.store(false, std::memory_order_release);   // fresh codec is usable

    // Bring up the src-pad streaming task that drains async output events.
    if (output_task_) output_task_->start();

    if (src_pad_) {
        Structure s(cfg_.mime == "video/avc" ? "video/x-h264" : "video/x-h265");
        s.set("stream-format", Value(std::string("byte-stream")));
        s.set("alignment",     Value(std::string("au")));
        s.set("width",         Value(static_cast<int64_t>(cfg_.width)));
        s.set("height",        Value(static_cast<int64_t>(cfg_.height)));
        src_pad_->set_current_caps(Caps::from_structure(std::move(s)));
        src_pad_->send_event(Event::make_caps(src_pad_->current_caps()));
    }
    return true;
}

void AndroidVideoEncoder::destroy_codec() {
    // Stop the output task BEFORE deleting the codec so process_output_() never
    // touches a freed AMediaCodec*. Wake it first (it waits on output_cv_, not
    // the Task cv) so the join returns promptly.
    destroying_.store(true, std::memory_order_release);
    output_cv_.notify_all();
    if (output_task_) output_task_->stop();
    {
        std::lock_guard<std::mutex> lk(output_lock_);
        output_q_.clear();
    }

    if (input_surface_) {
        ANativeWindow_release(input_surface_);
        input_surface_ = nullptr;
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
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
