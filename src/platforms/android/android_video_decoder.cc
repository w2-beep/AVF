#include "avf/platforms/android/android_video_decoder.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <media/NdkImage.h>
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include <chrono>
#include <cstring>

#include "avf/core/allocator.h"
#include "avf/core/buffer.h"
#include "avf/core/event.h"
#include "avf/core/logger.h"
#include "avf/core/memory.h"
#include "avf/core/message.h"
#include "avf/core/structure.h"

namespace avf {
namespace {
const char* const TAG = "avf::android::AndroidVideoDecoder";
}  // namespace

namespace android {

namespace {

int64_t ns_to_us(int64_t ns) noexcept { return ns / 1000; }
int64_t us_to_ns(int64_t us) noexcept { return us * 1000; }

const char* caps_to_mime(const std::string& structure_name) noexcept {
    if (structure_name == "video/x-h264") return "video/avc";
    if (structure_name == "video/x-h265") return "video/hevc";
    if (structure_name == "video/x-vp8")  return "video/x-vnd.on2.vp8";
    if (structure_name == "video/x-vp9")  return "video/x-vnd.on2.vp9";
    return nullptr;
}

}  // namespace

// ---- Async bridge ---------------------------------------------------------
struct AndroidVideoDecoder::AsyncBridge {
    static void on_input_avail(AMediaCodec* /*codec*/, void* userdata, int32_t index) {
        static_cast<AndroidVideoDecoder*>(userdata)->on_input_available(index);
    }
    static void on_output_avail(AMediaCodec* /*codec*/, void* userdata, int32_t index,
                                AMediaCodecBufferInfo* info) {
        if (!info) return;
        static_cast<AndroidVideoDecoder*>(userdata)->on_output_available(
            index, info->presentationTimeUs, info->flags, info->size);
    }
    static void on_format_changed(AMediaCodec* /*codec*/, void* userdata,
                                  AMediaFormat* /*format*/) {
        static_cast<AndroidVideoDecoder*>(userdata)->on_format_changed();
    }
    static void on_error(AMediaCodec* /*codec*/, void* userdata,
                         media_status_t error, int32_t /*actionCode*/,
                         const char* /*detail*/) {
        static_cast<AndroidVideoDecoder*>(userdata)->on_codec_error(error);
    }
};

// ---- ctor / dtor ----------------------------------------------------------
AndroidVideoDecoder::AndroidVideoDecoder(std::string name)
    : BaseDecoder(std::move(name)) {
    output_task_ = std::make_unique<Task>("vdec-out", [this] { output_loop_(); });
    if (sink_pad_) {
        sink_pad_->set_event_fn([](Pad* pad, EventPtr event) -> bool {
            auto* self = static_cast<AndroidVideoDecoder*>(pad->owner());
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
                case EventType::FlushStart:
                    self->handle_flush_start();
                    if (self->src_pad_) {
                        return self->src_pad_->send_event(std::move(event));
                    }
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

AndroidVideoDecoder::~AndroidVideoDecoder() { destroy_codec(); }

// ---- Caps / format --------------------------------------------------------
Result<void> AndroidVideoDecoder::set_format(const CapsPtr& caps) {
    if (!caps || caps->is_empty()) {
        return fail(ErrorCode::InvalidArgument, "empty caps");
    }
    const auto& s   = caps->structure_at(0);
    const auto* mime = caps_to_mime(s.name());
    if (!mime) return fail(ErrorCode::NotSupported, "unsupported codec");

    if (const auto* w = s.find("width");  w && w->is<int64_t>()) {
        width_ = static_cast<int32_t>(w->as<int64_t>());
    }
    if (const auto* h = s.find("height"); h && h->is<int64_t>()) {
        height_ = static_cast<int32_t>(h->as<int64_t>());
    }
    mime_ = mime;
    if (width_ <= 0 || height_ <= 0) {
        return fail(ErrorCode::InvalidArgument, "missing width/height");
    }

    // Pick up codec_data (avcC / hvcC). Even when an Annex-B BSF inlines
    // SPS/PPS at the head of the first packet, MediaCodec is happier when
    // csd-0 is set up-front at configure time.
    if (const auto* cd = s.find("codec_data"); cd && cd->is<std::string>()) {
        const auto& bytes = cd->as<std::string>();
        const auto* p = reinterpret_cast<const uint8_t*>(bytes.data());
        codec_data_.assign(p, p + bytes.size());
    }
    return ok();
}

// ---- State transitions ----------------------------------------------------
StateChangeReturn AndroidVideoDecoder::change_state_ready_to_paused() {
    if (mime_.empty()) {
        return StateChangeReturn::Async;
    }
    if (!create_codec(mime_, width_, height_,
                      codec_data_.empty() ? nullptr : codec_data_.data(),
                      codec_data_.size())) {
        return StateChangeReturn::Failure;
    }
    return StateChangeReturn::Success;
}

StateChangeReturn AndroidVideoDecoder::change_state_paused_to_ready() {
    destroy_codec();
    return StateChangeReturn::Success;
}

// ---- Frame I/O ------------------------------------------------------------
FlowReturn AndroidVideoDecoder::handle_frame(const BufferPtr& packet) {
    const uint64_t n = diag_in_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || (n % 50) == 0) {
        AVF_INFO(TAG, "handle_frame #%llu codec=%p mime=%s %dx%d sz=%zu",
                 (unsigned long long)n, (void*)codec_, mime_.c_str(),
                 width_, height_,
                 packet ? packet->total_size() : 0u);
    }
    if (!codec_) {
        if (!create_codec(mime_, width_, height_,
                          codec_data_.empty() ? nullptr : codec_data_.data(),
                          codec_data_.size())) {
            AVF_WARN(TAG, "handle_frame: codec unavailable (mime=%s %dx%d)",
                     mime_.c_str(), width_, height_);
            return FlowReturn::NotNegotiated;
        }
    }
    if (!packet || packet->memory_count() == 0) return FlowReturn::Ok;
    if (feed_one_input(packet)) return FlowReturn::Ok;
    // feed_one_input now blocks through a transient flush, so a false return
    // means either teardown (codec going away) or a genuine input error.
    // Teardown -> Flushing (the pipeline is stopping/flushing anyway, so the
    // upstream queue won't restore-and-retry). A real error -> Error + WARN.
    if (destroying_.load(std::memory_order_acquire)) {
        return FlowReturn::Flushing;
    }
    AVF_WARN(TAG, "vdec feed_one_input failed #%llu", (unsigned long long)n);
    return FlowReturn::Error;
}

Result<void> AndroidVideoDecoder::drain() {
    if (!codec_) return ok();
    eos_signaled_.store(true, std::memory_order_release);
    int32_t index = -1;
    {
        std::unique_lock<std::mutex> lk(input_lock_);
        input_cv_.wait_for(lk, std::chrono::milliseconds(500), [this] {
            return !pending_input_indices_.empty() ||
                   flushing_input_.load(std::memory_order_acquire);
        });
        if (!pending_input_indices_.empty()) {
            index = pending_input_indices_.front();
            pending_input_indices_.pop_front();
        }
    }
    if (index >= 0) {
        AMediaCodec_queueInputBuffer(codec_, index, 0, 0, 0,
                                     AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
        return ok();
    }
    AVF_WARN(TAG,
             "drain: no input buffer in 500ms, forwarding EOS directly "
             "(tail frames may be clipped)");
    if (src_pad_) src_pad_->send_event(Event::make_eos());
    return ok();
}

bool AndroidVideoDecoder::feed_one_input(const BufferPtr& packet) {
    int32_t index = -1;
    {
        std::unique_lock<std::mutex> lk(input_lock_);
        // Back-pressure, do NOT drop and do NOT busy-spin. Block until an input
        // buffer is ready, bailing only on teardown. This runs on the demux read
        // task / upstream queue worker (NOT the codec callback looper), so
        // blocking here is safe and IS the throttle: when downstream is
        // paused/full the codec stops returning input buffers and we simply park
        // instead of dropping packets (dropping mid-GOP corrupts the stream —
        // 花屏 on resume).
        //
        // flushing_input_ (a transient AMediaCodec_flush) means "wait", NOT
        // "drop": the packet is valid and will be fed once the flush completes.
        // Returning false here would make the upstream queue restore-to-head and
        // busy-retry with no backoff, flooding the CPU/log for the whole flush
        // window. Only destroying_ (codec teardown) makes us bail fast.
        uint64_t waits = 0;
        for (;;) {
            if (destroying_.load(std::memory_order_acquire)) return false;
            if (!flushing_input_.load(std::memory_order_acquire) &&
                !pending_input_indices_.empty()) {
                break;
            }
            if (!input_cv_.wait_for(lk, std::chrono::milliseconds(200), [this] {
                    return destroying_.load(std::memory_order_acquire) ||
                           (!flushing_input_.load(std::memory_order_acquire) &&
                            !pending_input_indices_.empty());
                })) {
                if (++waits % 25 == 0) {   // ~5s
                    const uint64_t n =
                        diag_feed_timeout_.fetch_add(1, std::memory_order_relaxed) + 1;
                    AVF_INFO(TAG,
                             "vdec feed_one_input waiting on input buffer "
                             "(%llus, downstream paused/full or mid-flush?) #%llu",
                             (unsigned long long)(waits / 5),
                             (unsigned long long)n);
                }
            }
        }
        index = pending_input_indices_.front();
        pending_input_indices_.pop_front();
    }

    // Codec input I/O under codec_io_lock_ (NOT input_lock_): mutually exclusive
    // with AMediaCodec_flush() (handle_flush_start) and stop/delete
    // (destroy_codec), so the codec cannot reclaim/free `in_buf` between
    // getInputBuffer() and the memcpy below (was SIGSEGV in __memcpy when
    // scrubbing/seeking during playback). This lock is never held by the ALooper,
    // so it cannot deadlock the looper that flush()/stop() must drain.
    std::lock_guard<std::mutex> io(codec_io_lock_);
    if (destroying_.load(std::memory_order_acquire) || !codec_) return false;

    size_t   in_cap = 0;
    uint8_t* in_buf = AMediaCodec_getInputBuffer(codec_, index, &in_cap);
    if (!in_buf || in_cap == 0) return false;

    // Splat all memory chunks into the codec input. Skip overflow defensively.
    size_t written = 0;
    for (size_t i = 0; i < packet->memory_count() && written < in_cap; ++i) {
        auto& mem = packet->memory_at(i);
        if (!mem) continue;
        MapInfo info{};
        if (!const_cast<Memory*>(mem.get())->map(MapMode::Read, &info)) continue;
        const size_t n = std::min<size_t>(info.size, in_cap - written);
        std::memcpy(in_buf + written, info.data, n);
        const_cast<Memory*>(mem.get())->unmap(&info);
        written += n;
    }

    const int64_t pts_us = packet->pts.is_valid()
                            ? ns_to_us(packet->pts.nanoseconds())
                            : 0;

    AMediaCodec_queueInputBuffer(codec_, index, 0, written,
                                 static_cast<uint64_t>(pts_us), /*flags=*/0);
    return true;
}

// ---- Async callbacks (codec thread) ---------------------------------------
void AndroidVideoDecoder::on_input_available(int32_t index) {
    const uint64_t n = diag_in_avail_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || (n % 30) == 0) {
        AVF_INFO(TAG, "on_input_available #%llu idx=%d", (unsigned long long)n, index);
    }
    {
        std::lock_guard<std::mutex> lk(input_lock_);
        pending_input_indices_.push_back(index);
    }
    input_cv_.notify_one();
}

void AndroidVideoDecoder::on_output_available(int32_t index, int64_t pts_us,
                                              uint32_t flags, int32_t size) {
    const bool eos = (flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
    const bool render = !(flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) && size > 0;
    const uint64_t n = diag_out_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || (n % 30) == 0 || eos) {
        AVF_INFO(TAG, "vdec on_output #%llu idx=%d size=%d eos=%d render=%d pts_us=%lld",
                 (unsigned long long)n, index, size, eos, render, (long long)pts_us);
    }
    const uint32_t gen =
        codec_handle_ ? codec_handle_->gen.load(std::memory_order_acquire) : 0;
    {
        std::lock_guard<std::mutex> lk(output_lock_);
        output_q_.push_back(OutputEvent{index, pts_us, flags, size, gen});
    }
    output_cv_.notify_one();
}

// Gen-checked codec-slot release. Safe to call off the ALooper: if a flush has
// bumped gen (or the codec is gone) it is a no-op and the slot is reclaimed by
// the flush/destroy instead.
void AndroidVideoDecoder::release_output_index_(int32_t index, uint32_t gen,
                                                bool render) {
    if (!codec_handle_) return;
    std::lock_guard<std::mutex> lk(codec_handle_->mu);
    if (!codec_handle_->codec) return;
    if (gen != codec_handle_->gen.load(std::memory_order_acquire)) return;
    AMediaCodec_releaseOutputBuffer(codec_handle_->codec, index, render);
}

// Drains one decoded-output notification on output_task_ (the decoder's src-pad
// streaming thread). ALL buffer construction, downstream push, and slot release
// happen here — never on the codec ALooper.
void AndroidVideoDecoder::output_loop_() {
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

void AndroidVideoDecoder::process_output_(const OutputEvent& ev) {
    const bool eos = (ev.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
    const bool render =
        !(ev.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) && ev.size > 0;

    if (eos) {
        AVF_INFO(TAG, "vdec output_loop: forwarding EOS event src_pad=%p",
                 (void*)src_pad_);
        if (src_pad_) src_pad_->send_event(Event::make_eos());
        // Empty EOS marker; flush()/destroy() reclaims it.
        return;
    }

    if (output_mode_ == VideoDecoderOutputMode::Surface) {
        if (!render || !codec_handle_) {
            release_output_index_(ev.index, ev.gen, /*render=*/false);
            return;
        }
        // Surface path: hand the codec slot downstream via the meta. The
        // consumer (collector worker / its release thread) returns it to the
        // codec — still off the ALooper.
        auto out      = Buffer::create();
        out->pts      = ClockTime(us_to_ns(ev.pts_us));
        out->duration = kClockTimeNone;

        auto m    = std::make_unique<AndroidVideoFrameMeta>();
        m->handle = codec_handle_;
        m->index  = ev.index;
        m->gen    = ev.gen;
        out->add_meta(std::move(m));

        (void)finish_frame(std::move(out));
        return;
    }

    // ImageReader path: copy NV12 out into a host-visible buffer, then release.
    size_t buf_size = 0;
    uint8_t* out_buf = codec_ ? AMediaCodec_getOutputBuffer(codec_, ev.index, &buf_size)
                              : nullptr;
    if (out_buf && buf_size > 0 && render) {
        auto out = Buffer::create_allocated(buf_size);
        if (out && out->memory_count() > 0) {
            MapInfo info{};
            if (out->memory_at(0)->map(MapMode::Write, &info) && info.data) {
                std::memcpy(info.data, out_buf, std::min<size_t>(info.size, buf_size));
                out->memory_at(0)->unmap(&info);
            }
            out->pts = ClockTime(us_to_ns(ev.pts_us));
            finish_frame(std::move(out));
        }
    }
    release_output_index_(ev.index, ev.gen, /*render=*/false);
}

void AndroidVideoDecoder::on_format_changed() {
    // No-op for skeleton. Real impl would publish updated caps downstream.
}

void AndroidVideoDecoder::on_codec_error(int32_t status) {
    AVF_ERROR(TAG, "MediaCodec error: %d", status);
    post_message(Message::make_error(
        this, Error(ErrorCode::Internal, "MediaCodec error")));
}

void AndroidVideoDecoder::handle_flush_start() {
    if (!codec_ || !codec_handle_) return;
    flushing_input_.store(true, std::memory_order_release);
    input_cv_.notify_all();

    // Invalidate every outstanding output buffer by bumping gen, then flush.
    //
    // CRITICAL: bump gen with a PLAIN ATOMIC, NOT under codec_handle_->mu.
    // handle_flush_start() runs on the worker thread (FlushStart is dispatched
    // synchronously from demux->seek()), while release_now() runs on the codec
    // ALooper (on_output_available -> finish_frame -> chain -> release_slot).
    // release_now() holds codec_handle_->mu ACROSS AMediaCodec_releaseOutputBuffer(),
    // and that NDK call can block when issued from the callback thread. If we
    // grabbed mu here to bump gen, we'd wait forever on a release parked inside
    // releaseOutputBuffer() — the exact deadlock observed on the 2nd seek: the
    // ALooper stops draining, on_input_available() never fires, feed_one_input()
    // wedges, and FLUSH_STOP never arrives. An atomic bump never blocks; once
    // gen moves, every release_now() that reads it short-circuits. A release that
    // already passed the gen check may race the flush, but AMediaCodec_flush()
    // invalidating a stale index is a benign NDK error return, not UB.
    // (flushing_input_ was set above so on_output_available short-circuits.)
    codec_handle_->gen.fetch_add(1, std::memory_order_release);

    // Drop output events not yet drained: their indices belong to pre-flush
    // frames that AMediaCodec_flush() is about to reclaim. Any event already
    // in-flight in process_output_() carries the old gen, so its release
    // short-circuits. Cleared without releasing here (flush does the reclaim).
    {
        std::lock_guard<std::mutex> ol(output_lock_);
        output_q_.clear();
    }
    // Serialise the flush+start against feed_one_input()'s codec input I/O via
    // codec_io_lock_: this guarantees no demux thread is mid getInputBuffer/
    // memcpy into a buffer that AMediaCodec_flush() is about to reclaim (the
    // SIGSEGV-in-__memcpy race). flushing_input_ (set above) keeps NEW feeds
    // parked; codec_io_lock_ drains any in-flight one. The lock is never held by
    // the ALooper, so flush()/start() draining the looper cannot deadlock.
    AVF_INFO(TAG, "handle_flush_start: calling AMediaCodec_flush");
    {
        std::lock_guard<std::mutex> io(codec_io_lock_);
        AMediaCodec_flush(codec_);
        {
            std::lock_guard<std::mutex> il(input_lock_);
            pending_input_indices_.clear();
        }
        AVF_INFO(TAG, "handle_flush_start: flush done, calling AMediaCodec_start");
        const auto rc = AMediaCodec_start(codec_);
        if (rc != AMEDIA_OK) {
            AVF_ERROR(TAG, "AMediaCodec_start after flush failed: %d",
                      static_cast<int>(rc));
        }
        AVF_INFO(TAG, "handle_flush_start: start rc=%d, exit", static_cast<int>(rc));
    }

    flushing_input_.store(false, std::memory_order_release);
    // Wake feed_one_input so a packet parked for the duration of the flush can
    // proceed (post-flush input buffers also arrive via on_input_available, but
    // notifying here makes resume prompt and predicate-correct).
    input_cv_.notify_all();
}

// ---- Codec lifecycle ------------------------------------------------------
bool AndroidVideoDecoder::create_codec(const std::string& mime, int32_t width,
                                       int32_t height, const uint8_t* csd0,
                                       size_t csd0_len) {
    if (codec_) return true;

    codec_ = AMediaCodec_createDecoderByType(mime.c_str());
    if (!codec_) {
        AVF_ERROR(TAG, "createDecoderByType(%s) failed", mime.c_str());
        return false;
    }

    AMediaFormat* fmt = AMediaFormat_new();
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, mime.c_str());
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH,  width);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, height);
    if (csd0 && csd0_len > 0) {
        AMediaFormat_setBuffer(fmt, "csd-0", csd0, csd0_len);
    }

    // Async callbacks.
    AMediaCodecOnAsyncNotifyCallback cb{
        &AsyncBridge::on_input_avail,
        &AsyncBridge::on_output_avail,
        &AsyncBridge::on_format_changed,
        &AsyncBridge::on_error,
    };
    AMediaCodec_setAsyncNotifyCallback(codec_, cb, this);

    ANativeWindow* surface = nullptr;
    if (output_mode_ == VideoDecoderOutputMode::Surface) {
        surface = output_window_;
    } else {
        // ImageReader for CPU access.
        AImageReader_new(width, height, /*format=*/35 /*YUV_420_888*/, /*maxImages=*/4,
                         &image_reader_);
        if (image_reader_) {
            AImageReader_getWindow(image_reader_, &surface);
        }
    }

    AVF_INFO(TAG, "create_codec: mime=%s %dx%d csd=%zuB surface=%p mode=%d",
             mime.c_str(), width, height, csd0_len, (void*)surface,
             static_cast<int>(output_mode_));

    if (AMediaCodec_configure(codec_, fmt, surface, /*crypto=*/nullptr, /*flags=*/0)
        != AMEDIA_OK) {
        AVF_ERROR(TAG, "MediaCodec configure failed");
        AMediaFormat_delete(fmt);
        destroy_codec();
        return false;
    }
    AMediaFormat_delete(fmt);

    if (AMediaCodec_start(codec_) != AMEDIA_OK) {
        AVF_ERROR(TAG, "MediaCodec start failed");
        destroy_codec();
        return false;
    }
    codec_started_.store(true, std::memory_order_release);
    destroying_.store(false, std::memory_order_release);   // fresh codec is usable

    // Publish the live codec to the shared handle used by emitted metas.
    codec_handle_ = std::make_shared<AndroidVideoFrameMeta::CodecHandle>();
    {
        std::lock_guard<std::mutex> lk(codec_handle_->mu);
        codec_handle_->codec = codec_;
        codec_handle_->gen.store(1, std::memory_order_release);
    }

    // Bring up the src-pad streaming task that drains async output events.
    if (output_task_) output_task_->start();
    return true;
}

void AndroidVideoDecoder::destroy_codec() {
    if (codec_handle_) {
        std::lock_guard<std::mutex> lk(codec_handle_->mu);
        codec_handle_->codec = nullptr;
        codec_handle_->gen.fetch_add(1, std::memory_order_release);
    }
    // Wake any thread blocked on feed_one_input() and make it BAIL (not wait)
    // before tearing the codec — distinct from flushing_input_, which means
    // "wait for a transient flush". Stays set until a new codec is created.
    destroying_.store(true, std::memory_order_release);
    input_cv_.notify_all();

    // Stop the output task BEFORE deleting the codec so process_output_() never
    // touches a freed codec. Wake it first (it waits on output_cv_, not the
    // Task cv) so the join returns promptly.
    output_cv_.notify_all();
    if (output_task_) output_task_->stop();
    {
        std::lock_guard<std::mutex> lk(output_lock_);
        output_q_.clear();
    }

    if (codec_) {
        // codec_io_lock_ so an in-flight feed_one_input() cannot be mid
        // getInputBuffer/queueInputBuffer on this codec while we stop+delete it
        // (destroying_ is already set, so the next feed bails). The ALooper never
        // holds codec_io_lock_, so stop() draining the looper cannot deadlock.
        std::lock_guard<std::mutex> io(codec_io_lock_);
        if (codec_started_.load()) AMediaCodec_stop(codec_);
        AMediaCodec_delete(codec_);
        codec_ = nullptr;
        codec_started_.store(false, std::memory_order_release);
    }
    codec_handle_.reset();
    if (output_format_) {
        AMediaFormat_delete(output_format_);
        output_format_ = nullptr;
    }
    if (image_reader_) {
        AImageReader_delete(image_reader_);
        image_reader_ = nullptr;
    }
    {
        std::lock_guard<std::mutex> lk(input_lock_);
        pending_input_indices_.clear();
    }
    flushing_input_.store(false, std::memory_order_release);
    eos_signaled_.store(false, std::memory_order_release);
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
