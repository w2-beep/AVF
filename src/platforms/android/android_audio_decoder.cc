#include "avf/platforms/android/android_audio_decoder.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <vector>

#include "avf/core/allocator.h"
#include "avf/core/buffer.h"
#include "avf/core/caps.h"
#include "avf/core/event.h"
#include "avf/core/logger.h"
#include "avf/core/memory.h"
#include "avf/core/message.h"
#include "avf/core/structure.h"

namespace avf {
const char* const TAG = "avf::android::AndroidAudioDecoder";

namespace android {

namespace {

int64_t ns_to_us(int64_t ns) noexcept { return ns / 1000; }
int64_t us_to_ns(int64_t us) noexcept { return us * 1000; }

const char* caps_to_mime(const std::string& name) noexcept {
    if (name == "audio/mpeg")    return "audio/mp4a-latm";   // AAC
    if (name == "audio/x-opus")  return "audio/opus";
    if (name == "audio/x-mpeg")  return "audio/mpeg";        // MP3
    return nullptr;
}

}  // namespace

struct AndroidAudioDecoder::AsyncBridge {
    static void on_input_avail(AMediaCodec*, void* ud, int32_t idx) {
        static_cast<AndroidAudioDecoder*>(ud)->on_input_available(idx);
    }
    static void on_output_avail(AMediaCodec*, void* ud, int32_t idx,
                                AMediaCodecBufferInfo* info) {
        if (info)
            static_cast<AndroidAudioDecoder*>(ud)->on_output_available(
                idx, info->presentationTimeUs, info->flags, info->size);
    }
    static void on_format_changed(AMediaCodec*, void*, AMediaFormat*) {}
    static void on_error(AMediaCodec*, void* ud, media_status_t err, int32_t, const char*) {
        static_cast<AndroidAudioDecoder*>(ud)->on_codec_error(err);
    }
};

AndroidAudioDecoder::AndroidAudioDecoder(std::string name)
    : BaseDecoder(std::move(name)) {
    output_task_ = std::make_unique<Task>("adec-out", [this] { output_loop_(); });
    if (sink_pad_) {
        sink_pad_->set_event_fn([](Pad* pad, EventPtr event) -> bool {
            auto* self = static_cast<AndroidAudioDecoder*>(pad->owner());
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

void AndroidAudioDecoder::handle_flush_start() {
    flushing_input_.store(true, std::memory_order_release);
    input_cv_.notify_all();
    if (codec_) {
        AMediaCodec_flush(codec_);
        // Drop stale pre-flush indices BEFORE start(): once start() returns
        // the codec begins firing fresh onInputBufferAvailable /
        // onOutputBufferAvailable callbacks on its own thread, and clearing
        // these deques after start() would race with the callbacks and wipe
        // the new indices — leaving feed_one_input to spin on a 200ms wait.
        {
            std::lock_guard<std::mutex> lk(input_lock_);
            pending_input_indices_.clear();
        }
        // Drop output events not yet drained: their indices belong to pre-flush
        // frames that AMediaCodec_flush() is about to reclaim. A release issued
        // on output_task_ for a stale index after flush is a benign NDK error.
        {
            std::lock_guard<std::mutex> lk(output_lock_);
            output_q_.clear();
        }
        // Async-callback mode: flush() leaves the codec in the Flushed
        // sub-state with callbacks suspended; start() resumes them.
        const auto rc = AMediaCodec_start(codec_);
        if (rc != AMEDIA_OK) {
            AVF_ERROR(TAG,
                      "AMediaCodec_start after flush failed: %d, rebuilding codec",
                      static_cast<int>(rc));
            destroy_codec();
            flushing_input_.store(false, std::memory_order_release);
            if (!create_codec()) {
                AVF_ERROR(TAG,
                          "create_codec failed after flush; audio branch is dead");
            }
            input_cv_.notify_all();
            return;
        }
    }
    flushing_input_.store(false, std::memory_order_release);
    // Wake a feed_one_input parked for the duration of the flush so it proceeds
    // promptly (post-flush input buffers also arrive via on_input_available,
    // but notifying here makes resume prompt and predicate-correct).
    input_cv_.notify_all();
}

AndroidAudioDecoder::~AndroidAudioDecoder() { destroy_codec(); }

Result<void> AndroidAudioDecoder::set_format(const CapsPtr& caps) {
    if (!caps || caps->is_empty()) {
        AVF_WARN(TAG, "set_format: empty caps");
        return fail(ErrorCode::InvalidArgument, "empty caps");
    }
    const auto& s = caps->structure_at(0);

    // Uncompressed PCM: no MediaCodec. Record the source layout and switch to
    // synchronous raw passthrough (see handle_raw_pcm).
    if (s.name() == "audio/x-raw") {
        raw_passthrough_ = true;
        std::string fmt = "S16LE";
        if (const auto* f = s.find("format"); f && f->is<std::string>()) {
            fmt = f->as<std::string>();
        }
        if      (fmt == "S16LE") raw_format_ = RawFormat::S16LE;
        else if (fmt == "S16BE") raw_format_ = RawFormat::S16BE;
        else if (fmt == "S24LE") raw_format_ = RawFormat::S24LE;
        else if (fmt == "S24BE") raw_format_ = RawFormat::S24BE;
        else if (fmt == "S32LE") raw_format_ = RawFormat::S32LE;
        else if (fmt == "S32BE") raw_format_ = RawFormat::S32BE;
        else if (fmt == "F32LE") raw_format_ = RawFormat::F32LE;
        else if (fmt == "U8")    raw_format_ = RawFormat::U8;
        else {
            AVF_WARN(TAG, "set_format: unsupported raw format '%s', assuming S16LE",
                     fmt.c_str());
        }
        if (const auto* r = s.find("rate"); r && r->is<int64_t>()) {
            sample_rate_ = static_cast<int32_t>(r->as<int64_t>());
        }
        if (const auto* c = s.find("channels"); c && c->is<int64_t>()) {
            channels_ = static_cast<int32_t>(c->as<int64_t>());
        }
        AVF_INFO(TAG, "set_format: raw PCM passthrough fmt=%s rate=%d ch=%d",
                 fmt.c_str(), sample_rate_, channels_);
        if (src_pad_ && sample_rate_ > 0 && channels_ > 0 && !emitted_raw_caps_) {
            Structure raw("audio/x-raw");
            raw.set("format",   Value(std::string("S16LE")));
            raw.set("rate",     Value(static_cast<int64_t>(sample_rate_)));
            raw.set("channels", Value(static_cast<int64_t>(channels_)));
            raw.set("layout",   Value(std::string("interleaved")));
            src_pad_->set_current_caps(Caps::from_structure(std::move(raw)));
            src_pad_->send_event(Event::make_caps(src_pad_->current_caps()));
            emitted_raw_caps_ = true;
        }
        return ok();
    }

    const auto* mime = caps_to_mime(s.name());
    AVF_INFO(TAG, "set_format: caps=%s -> mime=%s", s.name().c_str(),
             mime ? mime : "<unsupported>");
    if (!mime) return fail(ErrorCode::NotSupported, "unsupported audio codec");
    mime_ = mime;

    if (const auto* r = s.find("rate"); r && r->is<int64_t>()) {
        sample_rate_ = static_cast<int32_t>(r->as<int64_t>());
    }
    if (const auto* c = s.find("channels"); c && c->is<int64_t>()) {
        channels_ = static_cast<int32_t>(c->as<int64_t>());
    }
    // codec_data (AudioSpecificConfig for AAC, etc.). Demuxers stash the
    // raw byte string under "codec_data" using a std::string Value. Without
    // this, MediaCodec for AAC will accept input forever but never emit
    // output (no implicit decoder-config inside the bitstream).
    if (const auto* cd = s.find("codec_data"); cd && cd->is<std::string>()) {
        const auto& bytes = cd->as<std::string>();
        const auto* p = reinterpret_cast<const uint8_t*>(bytes.data());
        codec_data_.assign(p, p + bytes.size());
        AVF_INFO(TAG, "set_format: got codec_data %zuB", codec_data_.size());
    } else {
        AVF_WARN(TAG, "set_format: no codec_data in caps — AAC may produce no output");
    }

    // Emit raw output caps eagerly so the downstream audio sink can open its
    // Oboe stream during PAUSED. mp4/AAC always carries rate/channels in
    // esds, so we don't need the first decoded frame to know them.
    // MediaCodec defaults to S16LE PCM; the sink only consumes rate/ch.
    if (src_pad_ && sample_rate_ > 0 && channels_ > 0 && !emitted_raw_caps_) {
        Structure raw("audio/x-raw");
        raw.set("format",   Value(std::string("S16LE")));
        raw.set("rate",     Value(static_cast<int64_t>(sample_rate_)));
        raw.set("channels", Value(static_cast<int64_t>(channels_)));
        raw.set("layout",   Value(std::string("interleaved")));
        src_pad_->set_current_caps(Caps::from_structure(std::move(raw)));
        src_pad_->send_event(Event::make_caps(src_pad_->current_caps()));
        emitted_raw_caps_ = true;
    }
    return ok();
}

StateChangeReturn AndroidAudioDecoder::change_state_ready_to_paused() {
    if (raw_passthrough_) return StateChangeReturn::Success;  // no MediaCodec
    if (mime_.empty()) return StateChangeReturn::Async;
    if (!create_codec()) return StateChangeReturn::Failure;
    return StateChangeReturn::Success;
}

StateChangeReturn AndroidAudioDecoder::change_state_paused_to_ready() {
    destroy_codec();
    return StateChangeReturn::Success;
}

FlowReturn AndroidAudioDecoder::handle_frame(const BufferPtr& packet) {
    const uint64_t n = diag_in_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || (n % 100) == 0) {
        AVF_INFO(TAG, "handle_frame #%llu codec=%p mime=%s sz=%zu",
                 (unsigned long long)n, (void*)codec_, mime_.c_str(),
                 packet ? packet->total_size() : 0u);
    }
    if (raw_passthrough_) return handle_raw_pcm(packet);
    if (!codec_ && !create_codec()) {
        AVF_WARN(TAG, "handle_frame: codec unavailable (mime=%s)", mime_.c_str());
        return FlowReturn::NotNegotiated;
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
    AVF_WARN(TAG, "adec feed_one_input failed #%llu", (unsigned long long)n);
    return FlowReturn::Error;
}

void AndroidAudioDecoder::convert_to_s16le(const uint8_t* d, size_t n,
                                           std::vector<int16_t>& out) const {
    auto clampf = [](float x) -> int16_t {
        if (x < -1.0f) x = -1.0f;
        else if (x > 1.0f) x = 1.0f;
        return static_cast<int16_t>(std::lrintf(x * 32767.0f));
    };
    switch (raw_format_) {
        case RawFormat::S16LE: {
            const size_t ns = n / 2;
            out.resize(ns);
            if (ns) std::memcpy(out.data(), d, ns * 2);
            break;
        }
        case RawFormat::S16BE: {
            const size_t ns = n / 2;
            out.resize(ns);
            for (size_t i = 0; i < ns; ++i)
                out[i] = static_cast<int16_t>((d[2 * i] << 8) | d[2 * i + 1]);
            break;
        }
        case RawFormat::S24LE: {  // keep the top 16 bits (b2,b1)
            const size_t ns = n / 3;
            out.resize(ns);
            for (size_t i = 0; i < ns; ++i)
                out[i] = static_cast<int16_t>((d[3 * i + 2] << 8) | d[3 * i + 1]);
            break;
        }
        case RawFormat::S24BE: {
            const size_t ns = n / 3;
            out.resize(ns);
            for (size_t i = 0; i < ns; ++i)
                out[i] = static_cast<int16_t>((d[3 * i] << 8) | d[3 * i + 1]);
            break;
        }
        case RawFormat::S32LE: {  // keep the top 16 bits (b3,b2)
            const size_t ns = n / 4;
            out.resize(ns);
            for (size_t i = 0; i < ns; ++i)
                out[i] = static_cast<int16_t>((d[4 * i + 3] << 8) | d[4 * i + 2]);
            break;
        }
        case RawFormat::S32BE: {
            const size_t ns = n / 4;
            out.resize(ns);
            for (size_t i = 0; i < ns; ++i)
                out[i] = static_cast<int16_t>((d[4 * i] << 8) | d[4 * i + 1]);
            break;
        }
        case RawFormat::F32LE: {
            const size_t ns = n / 4;
            out.resize(ns);
            for (size_t i = 0; i < ns; ++i) {
                float f;
                std::memcpy(&f, d + 4 * i, 4);
                out[i] = clampf(f);
            }
            break;
        }
        case RawFormat::U8: {
            out.resize(n);
            for (size_t i = 0; i < n; ++i)
                out[i] = static_cast<int16_t>((static_cast<int>(d[i]) - 128) << 8);
            break;
        }
    }
}

FlowReturn AndroidAudioDecoder::handle_raw_pcm(const BufferPtr& packet) {
    if (!packet || packet->memory_count() == 0) return FlowReturn::Ok;

    // Gather the (possibly multi-memory) packet payload contiguously.
    std::vector<uint8_t> src;
    src.reserve(packet->total_size());
    for (size_t i = 0; i < packet->memory_count(); ++i) {
        auto& mem = packet->memory_at(i);
        if (!mem) continue;
        MapInfo info{};
        if (!const_cast<Memory*>(mem.get())->map(MapMode::Read, &info)) continue;
        const auto* b = static_cast<const uint8_t*>(info.data);
        src.insert(src.end(), b, b + info.size);
        const_cast<Memory*>(mem.get())->unmap(&info);
    }
    if (src.empty()) return FlowReturn::Ok;

    std::vector<int16_t> pcm;
    convert_to_s16le(src.data(), src.size(), pcm);
    if (pcm.empty()) return FlowReturn::Ok;

    const size_t nbytes = pcm.size() * sizeof(int16_t);
    auto out = Buffer::create_allocated(nbytes);
    if (!out || out->memory_count() == 0) return FlowReturn::Error;
    MapInfo info{};
    if (out->memory_at(0)->map(MapMode::Write, &info) && info.data) {
        std::memcpy(info.data, pcm.data(), std::min<size_t>(info.size, nbytes));
        out->memory_at(0)->unmap(&info);
    }
    out->pts = packet->pts;
    (void)finish_frame(std::move(out));
    return FlowReturn::Ok;
}

Result<void> AndroidAudioDecoder::drain() {
    if (raw_passthrough_) {
        // No codec to flush — all output was pushed synchronously in
        // handle_raw_pcm. Just forward EOS so downstream can finish.
        if (src_pad_) src_pad_->send_event(Event::make_eos());
        return ok();
    }
    if (!codec_) return ok();
    int32_t index = -1;
    {
        std::unique_lock<std::mutex> lk(input_lock_);
        input_cv_.wait_for(lk, std::chrono::milliseconds(500), [this] {
            return !pending_input_indices_.empty() ||
                   flushing_input_.load(std::memory_order_acquire) ||
                   destroying_.load(std::memory_order_acquire);
        });

        if (flushing_input_.load(std::memory_order_acquire) ||
            destroying_.load(std::memory_order_acquire)) {
            AVF_INFO(TAG,
                     "drain: flush/teardown in progress, dropping stale EOS");
            return ok();
        }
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
             "(trailing samples may be clipped)");
    if (src_pad_) src_pad_->send_event(Event::make_eos());
    return ok();
}

bool AndroidAudioDecoder::feed_one_input(const BufferPtr& packet) {
    // In async-callback mode, input buffer indices are delivered via
    // on_input_available(). The sync dequeueInputBuffer() API is not allowed
    // and always returns -EAGAIN. Block on a condvar instead.
    int32_t index = -1;
    {
        std::unique_lock<std::mutex> lk(input_lock_);
        // Back-pressure, do NOT drop and do NOT busy-spin. Block until an input
        // buffer is ready, bailing only on teardown. This runs on the demux read
        // task / upstream queue worker (NOT the codec callback looper), so
        // blocking here is safe and IS the throttle: when downstream is
        // paused/full the codec stops returning input buffers and we simply park
        // instead of dropping packets (dropping audio leaves gaps/glitches).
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
                             "adec feed_one_input waiting on input buffer "
                             "(%llus, downstream paused/full or mid-flush?) #%llu",
                             (unsigned long long)(waits / 5),
                             (unsigned long long)n);
                }
            }
        }
        index = pending_input_indices_.front();
        pending_input_indices_.pop_front();
    }
    size_t   cap = 0;
    uint8_t* p   = AMediaCodec_getInputBuffer(codec_, index, &cap);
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
    AMediaCodec_queueInputBuffer(codec_, index, 0, written,
                                 static_cast<uint64_t>(pts_us), 0);
    return true;
}

void AndroidAudioDecoder::on_input_available(int32_t index) {
    {
        std::lock_guard<std::mutex> lk(input_lock_);
        pending_input_indices_.push_back(index);
    }
    input_cv_.notify_one();
}

// PURE NOTIFICATION. Runs on MediaCodec's ALooper: only record the event and
// wake output_task_. No getOutputBuffer/copy, no finish_frame, no release — see
// the callback-thread rule. All of that happens on output_task_.
void AndroidAudioDecoder::on_output_available(int32_t index, int64_t pts_us,
                                              uint32_t flags, int32_t size) {
    const bool eos    = (flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
    const bool config = (flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) != 0;
    const uint64_t n = diag_out_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || (n % 100) == 0 || eos) {
        AVF_INFO(TAG, "on_output #%llu idx=%d size=%d eos=%d config=%d pts_us=%lld",
                 (unsigned long long)n, index, size, eos, config, (long long)pts_us);
    }
    {
        std::lock_guard<std::mutex> lk(output_lock_);
        output_q_.push_back(OutputEvent{index, pts_us, flags, size});
    }
    output_cv_.notify_one();
}

// Drains one decoded-output notification on output_task_ (the decoder's src-pad
// streaming thread). ALL PCM copy-out, downstream push, and slot release happen
// here — never on the codec ALooper.
void AndroidAudioDecoder::output_loop_() {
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

void AndroidAudioDecoder::process_output_(const OutputEvent& ev) {
    const bool eos    = (ev.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
    const bool config = (ev.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) != 0;

    // Copy the PCM out BEFORE releasing the slot.
    BufferPtr to_push;
    if (!config && ev.size > 0 && codec_) {
        size_t cap = 0;
        uint8_t* p = AMediaCodec_getOutputBuffer(codec_, ev.index, &cap);
        if (p && cap > 0) {
            const size_t ncopy = std::min<size_t>(cap, static_cast<size_t>(ev.size));
            auto out = Buffer::create_allocated(ncopy);
            if (out && out->memory_count() > 0) {
                MapInfo info{};
                if (out->memory_at(0)->map(MapMode::Write, &info) && info.data) {
                    std::memcpy(info.data, p, std::min<size_t>(info.size, ncopy));
                    out->memory_at(0)->unmap(&info);
                }
                out->pts = ClockTime(us_to_ns(ev.pts_us));
                to_push = std::move(out);
            }
        }
    }

    // Release the codec slot off the ALooper (data already copied out).
    if (codec_) AMediaCodec_releaseOutputBuffer(codec_, ev.index, /*render=*/false);

    if (to_push) {
        if (!emitted_raw_caps_ && src_pad_) {
            Structure s("audio/x-raw");
            s.set("format",   Value(std::string("S16LE")));
            s.set("rate",     Value(static_cast<int64_t>(sample_rate_)));
            s.set("channels", Value(static_cast<int64_t>(channels_)));
            s.set("layout",   Value(std::string("interleaved")));
            src_pad_->set_current_caps(Caps::from_structure(std::move(s)));
            src_pad_->send_event(Event::make_caps(src_pad_->current_caps()));
            emitted_raw_caps_ = true;
            AVF_INFO(TAG, "emitted raw caps: S16LE %dHz ch=%d", sample_rate_, channels_);
        }
        (void)finish_frame(std::move(to_push));
    }

    if (eos) {
        if (flushing_input_.load(std::memory_order_acquire) ||
            destroying_.load(std::memory_order_acquire)) {
            AVF_INFO(TAG,
                     "adec output_loop: dropping stale EOS (flush/teardown)");
            return;
        }
        AVF_INFO(TAG, "adec output_loop: forwarding EOS event downstream src_pad=%p",
                 (void*)src_pad_);
        if (src_pad_) src_pad_->send_event(Event::make_eos());
    }
}

void AndroidAudioDecoder::on_codec_error(int32_t status) {
    AVF_ERROR(TAG, "AudioDecoder MediaCodec error: %d", status);
    post_message(Message::make_error(
        this, Error(ErrorCode::Internal, "audio MediaCodec error")));
}

bool AndroidAudioDecoder::create_codec() {
    if (codec_) return true;
    AVF_INFO(TAG, "create_codec: mime=%s rate=%d ch=%d csd=%zuB",
             mime_.c_str(), sample_rate_, channels_, codec_data_.size());
    codec_ = AMediaCodec_createDecoderByType(mime_.c_str());
    if (!codec_) {
        AVF_ERROR(TAG, "createDecoderByType(%s) failed", mime_.c_str());
        return false;
    }
    AMediaFormat* fmt = AMediaFormat_new();
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, mime_.c_str());
    AMediaFormat_setInt32(fmt,  AMEDIAFORMAT_KEY_SAMPLE_RATE,    sample_rate_);
    AMediaFormat_setInt32(fmt,  AMEDIAFORMAT_KEY_CHANNEL_COUNT,  channels_);
    if (!codec_data_.empty()) {
        AMediaFormat_setBuffer(fmt, "csd-0", codec_data_.data(), codec_data_.size());
    }

    AMediaCodecOnAsyncNotifyCallback cb{
        &AsyncBridge::on_input_avail,
        &AsyncBridge::on_output_avail,
        &AsyncBridge::on_format_changed,
        &AsyncBridge::on_error,
    };
    AMediaCodec_setAsyncNotifyCallback(codec_, cb, this);

    const auto cfg = AMediaCodec_configure(codec_, fmt, nullptr, nullptr, 0);
    if (cfg != AMEDIA_OK) {
        AVF_ERROR(TAG, "MediaCodec configure failed: %d", (int)cfg);
        AMediaFormat_delete(fmt);
        destroy_codec();
        return false;
    }
    const auto st = AMediaCodec_start(codec_);
    if (st != AMEDIA_OK) {
        AVF_ERROR(TAG, "MediaCodec start failed: %d", (int)st);
        AMediaFormat_delete(fmt);
        destroy_codec();
        return false;
    }
    AMediaFormat_delete(fmt);
    codec_started_.store(true, std::memory_order_release);
    destroying_.store(false, std::memory_order_release);   // fresh codec is usable

    // Bring up the src-pad streaming task that drains async output events.
    if (output_task_) output_task_->start();
    return true;
}

void AndroidAudioDecoder::destroy_codec() {
    // Wake any thread blocked on feed_one_input() and make it BAIL (not wait)
    // before tearing the codec — distinct from flushing_input_, which means
    // "wait for a transient flush". Stays set until a new codec is created.
    destroying_.store(true, std::memory_order_release);
    input_cv_.notify_all();

    // Stop the output task BEFORE deleting the codec so process_output_() never
    // touches a freed AMediaCodec*. Wake it first (it waits on output_cv_, not
    // the Task cv) so the join returns promptly.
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
    flushing_input_.store(false, std::memory_order_release);
    emitted_raw_caps_ = false;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
