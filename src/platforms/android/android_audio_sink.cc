#include "avf/platforms/android/android_audio_sink.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <android/log.h>
#include <oboe/Oboe.h>

#include <atomic>
#include <cstring>
#include <thread>

#include "avf/core/event.h"
#include "avf/core/logger.h"
#include "avf/core/memory.h"
#include "avf/core/message.h"
#include "avf/core/structure.h"
#include "avf/platforms/android/types.h"

namespace avf {
namespace android {

const char* const TAG = "avf::android::AndroidAudioSink";

class AndroidAudioSink::OboeBridge final : public oboe::AudioStreamCallback {
public:
    explicit OboeBridge(AndroidAudioSink* owner) : owner_(owner) {}

    void reset_post_eos_log() noexcept {
        post_eos_underrun_logged_.store(false, std::memory_order_release);
    }

    oboe::DataCallbackResult onAudioReady(oboe::AudioStream* stream,
                                          void*              audio_data,
                                          int32_t            num_frames) override {
        const int32_t bytes_per_frame = stream->getBytesPerFrame();
        const size_t  need            = static_cast<size_t>(num_frames) *
                                        static_cast<size_t>(bytes_per_frame);

        auto* ring = owner_->ring_.get();
        size_t got = 0;
        if (ring) {
            got = ring->read(audio_data, need);
        }
        const uint64_t n = pull_count_.fetch_add(1, std::memory_order_relaxed) + 1;
        // Post-EOS underruns are the expected steady state — the stream
        // has ended and the ring is rightfully empty — so don't trigger
        // the per-underrun warn that's meant to surface real starvation.
        // One transition log (when EOS+drain first hits) is enough; from
        // there only the periodic heartbeat (every 100th pull) fires.
        const bool eos_drained =
            owner_->eos_seen_.load(std::memory_order_acquire) && got == 0;
        const bool first_post_eos_underrun =
            eos_drained &&
            !post_eos_underrun_logged_.exchange(true,
                                                std::memory_order_acq_rel);
        const bool spam_underrun = (got < need) && !eos_drained;
        if (n == 1 || (n % 100) == 0 || spam_underrun ||
            first_post_eos_underrun) {
            __android_log_print(ANDROID_LOG_INFO, "avf",
                "oboe pull #%llu need=%zu got=%zu underrun=%d%s",
                (unsigned long long)n, need, got, got < need,
                first_post_eos_underrun ? " (post-EOS, silencing further)"
                                        : "");
        }
        if (got < need) {
            // Underrun: pad the remainder with silence.
            std::memset(static_cast<uint8_t*>(audio_data) + got, 0, need - got);
        }
        return oboe::DataCallbackResult::Continue;
    }

    void onErrorAfterClose(oboe::AudioStream* /*stream*/, oboe::Result err) override {
        AVF_ERROR(TAG, "Oboe stream error: %d", static_cast<int>(err));
        // Real implementation would post a Message to the bus.
    }

private:
    AndroidAudioSink*     owner_;
    std::atomic<uint64_t> pull_count_{0};
    // Latches true the first time we observe an EOS+empty-ring underrun,
    // used to emit a single "post-EOS, silencing further" log line and
    // then keep quiet. Sticky for the bridge's lifetime — a fresh
    // editor / sink instance gets a fresh OboeBridge with this reset.
    std::atomic<bool>     post_eos_underrun_logged_{false};
};

// ---- AndroidAudioSink ------------------------------------------------------
AndroidAudioSink::AndroidAudioSink(std::string name)
    : BaseSink(std::move(name)),
      bridge_(std::make_unique<OboeBridge>(this)),
      clock_(std::make_unique<AndroidAudioClock>()) {
    install_pad_callbacks();
}

AndroidAudioSink::~AndroidAudioSink() { close_stream(); }

void AndroidAudioSink::install_pad_callbacks() {
    sink_pad_->set_chain_fn(&AndroidAudioSink::on_chain);
    sink_pad_->set_event_fn(&AndroidAudioSink::on_event);
}

FlowReturn AndroidAudioSink::on_chain(Pad* pad, BufferPtr buffer) {
    auto* self = static_cast<AndroidAudioSink*>(pad->owner());
    if (self->current_state() == State::Playing) {
        return self->render(buffer);
    }
    return self->preroll(buffer);
}

bool AndroidAudioSink::on_event(Pad* pad, EventPtr event) {
    auto* self = static_cast<AndroidAudioSink*>(pad->owner());
    if (!event) return false;
    switch (event->type()) {
        case EventType::Caps:
            return self->handle_caps(event->caps());
        case EventType::Eos:
            self->eos_seen_.store(true, std::memory_order_release);
            return true;
        case EventType::FlushStart: {
            if (self->ring_) self->ring_->reset();

            self->eos_seen_.store(false, std::memory_order_release);
            if (self->bridge_) self->bridge_->reset_post_eos_log();
            std::lock_guard<std::mutex> lk(self->pos_mu_);
            self->last_render_pts_ = kClockTimeNone;
            return true;
        }
        case EventType::FlushStop:
            self->last_flush_seqnum_.store(event->seqnum(),
                                           std::memory_order_release);
            self->pending_async_done_.store(true, std::memory_order_release);
            return true;
        case EventType::Segment: {
            std::lock_guard<std::mutex> lk(self->pos_mu_);
            self->segment_ = event->segment();
            return true;
        }
        default:
            return true;
    }
}

bool AndroidAudioSink::handle_caps(const CapsPtr& caps) {
    if (!caps || caps->is_empty() || caps->is_any()) return false;
    const auto& s = caps->structure_at(0);

    bool ok = false;
    if (const auto* rate_v = s.find("rate"); rate_v && rate_v->is<int64_t>()) {
        sample_rate_ = static_cast<int32_t>(rate_v->as<int64_t>());
        ok           = true;
    }
    if (const auto* ch_v = s.find("channels"); ch_v && ch_v->is<int64_t>()) {
        channels_ = static_cast<int32_t>(ch_v->as<int64_t>());
        ok       |= true;
    }
    if (ok) format_known_ = true;
    return ok;
}

// ---- State transitions -----------------------------------------------------
StateChangeReturn AndroidAudioSink::change_state_null_to_ready() {
    ring_ = std::make_unique<SpscByteRing>(ring_capacity_);
    return StateChangeReturn::Success;
}

StateChangeReturn AndroidAudioSink::change_state_ready_to_paused() {
    if (format_known_) {
        if (!open_stream()) return StateChangeReturn::Failure;
    }
    // 返回 Async:语义是"PAUSED 还没真正完成,要等 preroll(收到第一个 buffer)才算完"
    return StateChangeReturn::Async;  // signals preroll-pending semantics
}

StateChangeReturn AndroidAudioSink::change_state_paused_to_playing() {
    if (!stream_.load(std::memory_order_acquire)) {
        if (!format_known_) {
            AVF_ERROR(TAG, "AudioSink: format still unknown at PLAYING");
            return StateChangeReturn::Failure;
        }
        if (!open_stream()) return StateChangeReturn::Failure;
    }
    auto* s = stream_.load(std::memory_order_acquire);
    if (s) {
        const auto rc = s->requestStart();
        if (rc != oboe::Result::OK) {
            AVF_ERROR(TAG, "AudioSink: requestStart failed: %d", static_cast<int>(rc));
            return StateChangeReturn::Failure;
        }
        AVF_INFO(TAG, "AudioSink PAUSED -> PLAYING: oboe requestStart ok (stream=%p)",
                 (void*)s);
    }
    return StateChangeReturn::Success;
}

StateChangeReturn AndroidAudioSink::change_state_playing_to_paused() {
    auto* s = stream_.load(std::memory_order_acquire);
    if (s) s->requestPause();
    // 重置音频时钟的锚点。getTimestamp() 在 pause 期间可能仍然
    // 返回上一次的(a_pos, a_sys)，重置后让 vsink 的 PLL 在拿到
    // 真正的"恢复后"样本之前老老实实跳过校正(sync_anchor 会返回 false)。
    if (clock_) clock_->reset_anchor();
    AVF_INFO(TAG, "AudioSink PLAYING -> PAUSED: oboe requestPause + clock anchor reset (stream=%p)",
             (void*)s);
    return StateChangeReturn::Success;
}

StateChangeReturn AndroidAudioSink::change_state_paused_to_ready() {
    close_stream();
    if (ring_) ring_->reset();
    pending_async_done_.store(false, std::memory_order_release);
    last_flush_seqnum_.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(pos_mu_);
        last_render_pts_ = kClockTimeNone;
        segment_         = Segment{};
    }
    return StateChangeReturn::Success;
}

StateChangeReturn AndroidAudioSink::change_state_ready_to_null() {
    ring_.reset();
    return StateChangeReturn::Success;
}

// ---- BaseSink hooks --------------------------------------------------------
FlowReturn AndroidAudioSink::preroll(const BufferPtr& buffer) {
    // For PAUSED, we accept the first buffer to confirm preroll completed.
    // We don't push it to the hardware (stream isn't started yet).
    (void)buffer;
    return FlowReturn::Ok;
}

FlowReturn AndroidAudioSink::render(const BufferPtr& buffer) {
    if (!buffer || buffer->memory_count() == 0 || !ring_) return FlowReturn::Ok;

    // Throttled diagnostic: confirm audio is actually arriving at the sink
    // and the stream is in PLAYING (chain() routed us here).
    const uint64_t n = render_count_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 1 || (n % 50) == 0) {
        auto* s = stream_.load(std::memory_order_acquire);
        AVF_INFO(TAG, "render #%llu pts=%lldns stream=%p state=%d",
                 (unsigned long long)n,
                 (long long)(buffer->pts.is_valid() ? buffer->pts.nanoseconds() : -1),
                 (void*)s,
                 s ? static_cast<int>(s->getState()) : -1);
    }

    if (buffer->pts.is_valid()) {
        std::lock_guard<std::mutex> lk(pos_mu_);
        last_render_pts_ = buffer->pts;
    }

    if (pending_async_done_.exchange(false, std::memory_order_acq_rel)) {
        const uint32_t seq = last_flush_seqnum_.load(std::memory_order_acquire);
        post_message(Message::make_async_done(this, seq));
    }

    constexpr int kMaxWaitMs   = 50;
    constexpr int kSleepStepUs = 500;
    for (size_t i = 0; i < buffer->memory_count(); ++i) {
        auto& mem = buffer->memory_at(i);
        if (!mem) continue;
        MapInfo info{};
        if (!const_cast<Memory*>(mem.get())->map(MapMode::Read, &info) ||
            !info.data || info.size == 0) {
            continue;
        }
        const auto* p   = static_cast<const uint8_t*>(info.data);
        size_t      rem = info.size;
        int waited_us = 0;
        while (rem > 0) {
            const size_t n = ring_->write(p, rem);
            if (n == 0) {
                if (waited_us >= kMaxWaitMs * 1000) {
                    const uint64_t d = drop_bytes_.fetch_add(rem, std::memory_order_relaxed) + rem;
                    AVF_WARN(TAG, "render: ring full, drop %zuB (total dropped=%llu)",
                             rem, (unsigned long long)d);
                    break;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(kSleepStepUs));
                waited_us += kSleepStepUs;
                continue;
            }
            p   += n;
            rem -= n;
            waited_us = 0;
        }
        const_cast<Memory*>(mem.get())->unmap(&info);
    }
    return FlowReturn::Ok;
}

// ---- Helpers --------------------------------------------------------------
bool AndroidAudioSink::open_stream() {
    oboe::AudioStreamBuilder builder;
    builder.setDirection(oboe::Direction::Output)
           ->setSharingMode(oboe::SharingMode::Exclusive)
           ->setPerformanceMode(oboe::PerformanceMode::LowLatency)
           ->setFormat(oboe::AudioFormat::I16)
           ->setSampleRate(sample_rate_)
           ->setChannelCount(channels_)
           ->setCallback(bridge_.get());

    oboe::AudioStream* raw = nullptr;
    const auto rc = builder.openStream(&raw);
    if (rc != oboe::Result::OK || raw == nullptr) {
        AVF_ERROR(TAG, "AudioSink: openStream failed: %d", static_cast<int>(rc));
        return false;
    }
    stream_.store(raw, std::memory_order_release);
    clock_->attach_stream(raw);
    return true;
}

size_t AndroidAudioSink::write_external(const void* data, size_t bytes) noexcept {
    if (!ring_ || !data || bytes == 0) return 0;
    return ring_->write(static_cast<const uint8_t*>(data), bytes);
}

void AndroidAudioSink::flush_external() noexcept {
    if (ring_) ring_->reset();
}

ClockTime AndroidAudioSink::current_position() const noexcept {
    std::lock_guard<std::mutex> lk(pos_mu_);
    if (!last_render_pts_.is_valid()) {
        return segment_.start.is_valid() ? segment_.start : kClockTimeNone;
    }
    // last_render_pts_ is in the upstream timestamp domain (i.e. matches
    // `segment_.start` on the first frame after a seek). For audio we report
    // it as-is; no running-time math is needed because we never re-anchor.
    return last_render_pts_;
}

void AndroidAudioSink::close_stream() {
    auto* s = stream_.exchange(nullptr, std::memory_order_acq_rel);
    if (!s) return;
    clock_->detach_stream();
    s->stop();
    s->close();
    delete s;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
