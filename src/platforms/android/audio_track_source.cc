#include "avf/platforms/android/audio_track_source.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

#include "avf/core/audio_time.h"
#include "avf/core/buffer.h"
#include "avf/core/element.h"
#include "avf/core/event.h"
#include "avf/core/logger.h"
#include "avf/core/memory.h"
#include "avf/core/pad.h"
#include "avf/core/pipeline.h"
#include "avf/core/track_source.h"
#include "avf/base/base_decoder.h"
#include "avf/platforms/android/android_audio_decoder.h"
#include "avf/platforms/ffmpeg/ffmpeg_demux.h"
#ifdef AVF_HAS_FFMPEG
#include "avf/platforms/ffmpeg/ffmpeg_audio_decoder.h"
#endif

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::AudioTrackSource";

// Canonical (48 kHz) wrappers over the rate-parameterized core helpers.
inline int64_t frames_to_ns(int64_t frames) { return avf::frames_to_ns(frames, kAudioRate); }
inline int64_t ns_to_frames(int64_t ns)     { return avf::ns_to_frames(ns, kAudioRate); }

// Bounded, blocking PCM collector (the audio analog of VideoTrackSource's
// CollectorSink). Decoded S16 buffers arrive on the decoder's src-pad streaming
// task; chain() BLOCKS when the queue is full so the whole demux->adec chain
// back-pressures (decoded PCM is CPU memory, so unlike the video path there is
// no codec-slot pool to throttle it — the bounded queue is the back-pressure).
class PcmCollector final : public Element {
public:
    struct Item {
        BufferPtr buffer;
        int64_t   pts_ns = 0;
        bool      eos    = false;
    };

    explicit PcmCollector(std::string name, size_t capacity = 24)
        : Element(std::move(name)), cap_(capacity ? capacity : 1) {
        sink_pad_ = add_pad("sink", PadDirection::Sink);
        sink_pad_->set_chain_fn([](Pad* p, BufferPtr buf) -> FlowReturn {
            return static_cast<PcmCollector*>(p->owner())->chain(std::move(buf));
        });
        sink_pad_->set_event_fn([](Pad* p, EventPtr ev) -> bool {
            return static_cast<PcmCollector*>(p->owner())->event(std::move(ev));
        });
    }

    [[nodiscard]] Pad*    sink_pad() const noexcept { return sink_pad_; }
    [[nodiscard]] int32_t rate()     const noexcept { return rate_.load(); }
    [[nodiscard]] int32_t channels() const noexcept { return channels_.load(); }

    void begin_flush() {
        std::lock_guard<std::mutex> lk(mu_);
        flushing_ = true;
        q_.clear();
        not_empty_cv_.notify_all();
        not_full_cv_.notify_all();
    }
    void end_flush() {
        std::lock_guard<std::mutex> lk(mu_);
        flushing_ = false;
        not_full_cv_.notify_all();
    }
    bool wait_flushed(uint32_t seqnum) {
        std::unique_lock<std::mutex> lk(mu_);
        // Diagnostic: the seek handshake has no timeout. If the matching
        // FLUSH_STOP never reaches this collector, the audio worker parks here
        // forever and the whole mix goes silent. Warn every 2s (without changing
        // the wait) so a hang is visible in the device log.
        while (!stop_ && flushed_seqnum_ != seqnum) {
            if (flush_cv_.wait_for(lk, std::chrono::seconds(2)) ==
                std::cv_status::timeout) {
                AVF_WARN(TAG,
                         "[%s] wait_flushed stalled seq=%u flushed=%u flushing=%d",
                         name().c_str(), seqnum, flushed_seqnum_,
                         flushing_ ? 1 : 0);
            }
        }
        return !stop_;
    }
    bool pop(Item& out, int timeout_ms) {
        std::unique_lock<std::mutex> lk(mu_);
        if (!not_empty_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                                    [&] { return stop_ || !q_.empty(); })) {
            return false;
        }
        if (stop_ || q_.empty()) return false;
        out = std::move(q_.front());
        q_.pop_front();
        not_full_cv_.notify_one();
        return true;
    }
    void stop() {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
        q_.clear();
        not_empty_cv_.notify_all();
        not_full_cv_.notify_all();
        flush_cv_.notify_all();
    }

private:
    FlowReturn chain(BufferPtr buf) {
        std::unique_lock<std::mutex> lk(mu_);
        not_full_cv_.wait(lk, [&] {
            return stop_ || flushing_ || q_.size() < cap_;
        });
        if (stop_)    return FlowReturn::Flushing;
        if (flushing_) return FlowReturn::Ok;  // drop pre-FlushStop buffers
        const int64_t pts = (buf && buf->pts.is_valid()) ? buf->pts.nanoseconds() : 0;
        q_.push_back(Item{std::move(buf), pts, false});
        not_empty_cv_.notify_one();
        return FlowReturn::Ok;
    }

    bool event(EventPtr ev) {
        if (!ev) return true;
        switch (ev->type()) {
            case EventType::Caps: {
                if (const auto& caps = ev->caps(); caps && !caps->is_empty()) {
                    const auto& s = caps->structure_at(0);
                    if (const auto* r = s.find("rate"); r && r->is<int64_t>())
                        rate_.store(static_cast<int32_t>(r->as<int64_t>()));
                    if (const auto* c = s.find("channels"); c && c->is<int64_t>())
                        channels_.store(static_cast<int32_t>(c->as<int64_t>()));
                }
                break;
            }
            case EventType::FlushStart: {
                std::lock_guard<std::mutex> lk(mu_);
                flushing_ = true;
                q_.clear();
                not_empty_cv_.notify_all();
                not_full_cv_.notify_all();
                break;
            }
            case EventType::FlushStop: {
                std::lock_guard<std::mutex> lk(mu_);
                flushing_       = false;
                flushed_seqnum_ = ev->seqnum();
                flush_cv_.notify_all();
                not_full_cv_.notify_all();
                break;
            }
            case EventType::Eos: {
                std::lock_guard<std::mutex> lk(mu_);
                q_.push_back(Item{nullptr, 0, true});
                not_empty_cv_.notify_one();
                break;
            }
            default:
                break;
        }
        return true;
    }

    Pad*                    sink_pad_ = nullptr;
    const size_t            cap_;
    std::mutex              mu_;
    std::condition_variable not_empty_cv_;
    std::condition_variable not_full_cv_;
    std::condition_variable flush_cv_;
    std::deque<Item>        q_;
    bool                    flushing_       = false;
    bool                    stop_           = false;
    uint32_t                flushed_seqnum_ = 0;
    std::atomic<int32_t>    rate_{0};
    std::atomic<int32_t>    channels_{0};
};

}  // namespace

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------
struct AudioTrackSource::Impl {
    std::string name;
    std::string source_url;
    int         source_fd = -1;

    std::unique_ptr<Pipeline>             pipeline;
    std::shared_ptr<ffmpeg::FfmpegDemux>  demux;
    std::shared_ptr<BaseDecoder>          adec;   // Ffmpeg (sw) or Android (hw)
    std::shared_ptr<PcmCollector>         collector;

    AudioDecodeMode decode_mode = AudioDecodeMode::Software;  // ADR-0047

    bool      opened    = false;
    bool      has_audio = false;
    ClockTime duration{kClockTimeNone};

    // Canonical-domain re-chunk FIFO (interleaved f32, kAudioChannels-major).
    std::vector<float> fifo;
    size_t             head = 0;     // consumed offset (in floats)
    bool               eos  = false; // decoder reached end; drain swr then stop

    // libswresample S16(in_rate,in_ch) -> FLT(48k, stereo). Recreated lazily
    // when the input format is first seen or changes (or after a seek).
    SwrContext* swr        = nullptr;
    int32_t     swr_in_rate = 0;
    int32_t     swr_in_ch   = 0;

    // Source pts (ns) of the next sample to emit. Initialised from the first
    // decoded buffer after open()/seek so emitted blocks carry real source time.
    int64_t next_pts_ns    = 0;
    bool    pts_inited      = false;

    bool     streaming  = false;
    uint32_t seek_seqnum = 0;
    std::mutex get_mu;

    [[nodiscard]] size_t fifo_frames() const {
        return (fifo.size() - head) / static_cast<size_t>(kAudioChannels);
    }

    void compact() {
        if (head == 0) return;
        if (head == fifo.size()) { fifo.clear(); head = 0; return; }
        if (head > 16384) {  // keep the working set small
            fifo.erase(fifo.begin(), fifo.begin() + static_cast<long>(head));
            head = 0;
        }
    }

    void reset_swr() {
        if (swr) { swr_free(&swr); swr = nullptr; }
        swr_in_rate = swr_in_ch = 0;
    }

    bool ensure_swr(int32_t in_rate, int32_t in_ch) {
        if (swr && swr_in_rate == in_rate && swr_in_ch == in_ch) return true;
        reset_swr();
        AVChannelLayout out_layout;
        AVChannelLayout in_layout;
        av_channel_layout_default(&out_layout, kAudioChannels);
        av_channel_layout_default(&in_layout, in_ch);
        const int rc = swr_alloc_set_opts2(&swr,
            &out_layout, AV_SAMPLE_FMT_FLT, kAudioRate,
            &in_layout,  AV_SAMPLE_FMT_S16, in_rate,
            0, nullptr);
        av_channel_layout_uninit(&out_layout);
        av_channel_layout_uninit(&in_layout);
        if (rc < 0 || !swr || swr_init(swr) < 0) {
            AVF_ERROR(TAG, "[%s] swr init failed (in %dHz/%dch)", name.c_str(),
                      in_rate, in_ch);
            reset_swr();
            return false;
        }
        swr_in_rate = in_rate;
        swr_in_ch   = in_ch;
        return true;
    }

    // Resample one decoded S16 buffer into the canonical FIFO.
    void resample_into_fifo(const BufferPtr& buf) {
        const int32_t in_rate = collector->rate();
        const int32_t in_ch   = collector->channels();
        if (in_rate <= 0 || in_ch <= 0 || !ensure_swr(in_rate, in_ch)) return;
        if (!buf || buf->memory_count() == 0) return;

        for (size_t i = 0; i < buf->memory_count(); ++i) {
            auto& mem = buf->memory_at(i);
            if (!mem) continue;
            MapInfo info{};
            if (!const_cast<Memory*>(mem.get())->map(MapMode::Read, &info) ||
                !info.data || info.size == 0) {
                continue;
            }
            const int in_frames =
                static_cast<int>(info.size / (sizeof(int16_t) * static_cast<size_t>(in_ch)));
            if (in_frames > 0) {
                const int out_cap = swr_get_out_samples(swr, in_frames);
                if (out_cap > 0) {
                    std::vector<float> out(static_cast<size_t>(out_cap) * kAudioChannels);
                    const uint8_t* in_data[1] = { static_cast<const uint8_t*>(info.data) };
                    uint8_t*       out_data[1] = { reinterpret_cast<uint8_t*>(out.data()) };
                    const int got = swr_convert(swr, out_data, out_cap, in_data, in_frames);
                    if (got > 0) {
                        fifo.insert(fifo.end(), out.begin(),
                                    out.begin() + static_cast<long>(got) * kAudioChannels);
                    }
                }
            }
            const_cast<Memory*>(mem.get())->unmap(&info);
        }
    }

    // Drain libswresample's internal buffer at EOS into the FIFO.
    void flush_swr_into_fifo() {
        if (!swr) return;
        const int out_cap = swr_get_out_samples(swr, 0);
        if (out_cap <= 0) return;
        std::vector<float> out(static_cast<size_t>(out_cap) * kAudioChannels);
        uint8_t* out_data[1] = { reinterpret_cast<uint8_t*>(out.data()) };
        const int got = swr_convert(swr, out_data, out_cap, nullptr, 0);
        if (got > 0) {
            fifo.insert(fifo.end(), out.begin(),
                        out.begin() + static_cast<long>(got) * kAudioChannels);
        }
    }

    // Pump the decoder until the FIFO holds >= want frames, or EOS.
    Result<void> fill_fifo(int64_t want) {
        while (!eos && static_cast<int64_t>(fifo_frames()) < want) {
            PcmCollector::Item item;
            if (!collector->pop(item, /*timeout_ms=*/300)) {
                return fail(ErrorCode::Timeout, "AudioTrackSource: decode stalled");
            }
            if (item.eos) {
                eos = true;
                flush_swr_into_fifo();
                break;
            }
            if (!pts_inited) {
                next_pts_ns = item.pts_ns;
                pts_inited  = true;
            }
            resample_into_fifo(item.buffer);
        }
        return ok();
    }

    // After a seek, land sample-accurately on target_ns by discarding every
    // decoded frame before it. A freshly-seeked demux starts at/before the
    // request, and an AAC stream additionally emits encoder-delay PRIMING frames
    // at negative pts (pure silence). Without this drop, a clip's first emitted
    // block is that priming/pre-roll silence — at a clip boundary it reads as a
    // ~10 ms gap (the audible "break" at the splice). Pumps the decoder as needed
    // and stops at EOS if target is past the stream end.
    Result<void> skip_to(int64_t target_ns) {
        if (!start_streaming()) {
            return fail(ErrorCode::Internal, "AudioTrackSource: cannot start decode graph");
        }
        for (;;) {
            if (auto rc = fill_fifo(kAudioBlockFrames); !rc) return rc;
            if (!pts_inited) return ok();  // nothing decoded (immediate EOS)
            const int64_t drop = ns_to_frames(target_ns - next_pts_ns);
            if (drop <= 0) return ok();    // FIFO head already at/after target
            const int64_t avail = static_cast<int64_t>(fifo_frames());
            const int64_t take  = std::min<int64_t>(drop, avail);
            head        += static_cast<size_t>(take) * kAudioChannels;
            next_pts_ns += frames_to_ns(take);
            compact();
            if (eos && fifo_frames() == 0) return ok();  // ran out before target
        }
    }

    // 将 FIFO 中的音频块输出到 out
    void emit_block(AudioBlock& out) {
        const int64_t avail = static_cast<int64_t>(fifo_frames());
        const int64_t n     = std::min<int64_t>(kAudioBlockFrames, avail);
        out.samples.assign(fifo.begin() + static_cast<long>(head),
                           fifo.begin() + static_cast<long>(head) +
                               static_cast<long>(n) * kAudioChannels);
        out.frames = n;
        out.pts    = ClockTime(next_pts_ns);
        out.silent = false;
        head      += static_cast<size_t>(n) * kAudioChannels;
        next_pts_ns += frames_to_ns(n);
        compact();
    }

    bool start_streaming() {
        if (streaming) return true;
        if (pipeline->current_state() != State::Playing &&
            pipeline->change_state(State::Playing) == StateChangeReturn::Failure) {
            return false;
        }
        collector->end_flush();
        if (demux->current_state() != State::Playing) {
            demux->change_state(State::Playing);
        }
        streaming = true;
        return true;
    }
};

// ---------------------------------------------------------------------------
// Ctor / dtor / config
// ---------------------------------------------------------------------------
AudioTrackSource::AudioTrackSource(std::string name)
    : impl_(std::make_unique<Impl>()) {
    impl_->name = std::move(name);
}

AudioTrackSource::~AudioTrackSource() { if (impl_) close(); }

void AudioTrackSource::set_source_url(std::string url) {
    impl_->source_url = std::move(url);
    impl_->source_fd  = -1;
}
void AudioTrackSource::set_source_fd(int fd) {
    impl_->source_fd = fd;
    impl_->source_url.clear();
}
void AudioTrackSource::set_decode_mode(AudioDecodeMode mode) {
    impl_->decode_mode = mode;
}

Result<void> AudioTrackSource::open() {
    if (impl_->opened) return ok();
    if (impl_->source_url.empty() && impl_->source_fd < 0) {
        return fail(ErrorCode::InvalidState, "AudioTrackSource: no source set");
    }

    impl_->pipeline = std::make_unique<Pipeline>(impl_->name + "-pipeline");

    impl_->demux = std::make_shared<ffmpeg::FfmpegDemux>(impl_->name + "-demux");
    if (impl_->source_fd >= 0) impl_->demux->set_source_fd(impl_->source_fd);
    else                       impl_->demux->set_source_url(impl_->source_url);
    impl_->pipeline->add(impl_->demux);
    if (impl_->demux->change_state(State::Paused) == StateChangeReturn::Failure) {
        close();
        return fail(ErrorCode::IoFailed, "AudioTrackSource: demux failed to open");
    }
    impl_->duration = impl_->demux->duration();

    Pad* ap = impl_->demux->audio_pad();
    if (!ap) {
        // No audio stream: a valid state — the AudioTrack treats this clip as silent.
        impl_->has_audio = false;
        impl_->opened    = true;
        AVF_INFO(TAG, "[%s] opened: no audio stream (silent clip)", impl_->name.c_str());
        return ok();
    }

    // Decoder backend factory (ADR-0047). Software (libavcodec) is the default;
    // it has no MediaCodec create/flush warmup silence and is deterministic.
    // Falls back to hardware when FFmpeg isn't compiled in.
    bool want_software = impl_->decode_mode != AudioDecodeMode::Hardware;
#ifndef AVF_HAS_FFMPEG
    want_software = false;
#endif
#ifdef AVF_HAS_FFMPEG
    if (want_software) {
        impl_->adec =
            std::make_shared<ffmpeg::FfmpegAudioDecoder>(impl_->name + "-adec-sw");
        AVF_INFO(TAG, "[%s] audio decode backend: software (libavcodec)",
                 impl_->name.c_str());
    }
#endif
    if (!impl_->adec) {
        impl_->adec = std::make_shared<AndroidAudioDecoder>(impl_->name + "-adec");
        AVF_INFO(TAG, "[%s] audio decode backend: hardware (MediaCodec)",
                 impl_->name.c_str());
    }
    impl_->collector = std::make_shared<PcmCollector>(impl_->name + "-collector");
    impl_->pipeline->add(impl_->adec);
    impl_->pipeline->add(impl_->collector);

    if (auto r = Pad::link(ap, impl_->adec->sink_pad()); !r) {
        close();
        return fail(ErrorCode::Internal, "AudioTrackSource: link demux->adec failed");
    }
    if (auto r = Pad::link(impl_->adec->src_pad(), impl_->collector->sink_pad()); !r) {
        close();
        return fail(ErrorCode::Internal, "AudioTrackSource: link adec->collector failed");
    }
    if (CapsPtr acaps = ap->current_caps()) {
        if (auto efn = impl_->adec->sink_pad()->event_fn()) {
            efn(impl_->adec->sink_pad(), Event::make_caps(acaps));
        }
    }
    if (impl_->pipeline->change_state(State::Paused) == StateChangeReturn::Failure) {
        close();
        return fail(ErrorCode::Internal, "AudioTrackSource: graph failed to reach PAUSED");
    }

    impl_->has_audio = true;
    impl_->opened    = true;
    AVF_INFO(TAG, "[%s] opened: audio duration=%lldus source=%s", impl_->name.c_str(),
             (long long)impl_->duration.microseconds(),
             impl_->source_fd >= 0 ? "fd" : impl_->source_url.c_str());
    return ok();
}

void AudioTrackSource::close() {
    if (impl_->collector) impl_->collector->stop();
    if (impl_->pipeline)  (void)impl_->pipeline->change_state(State::Null);
    else if (impl_->demux) (void)impl_->demux->change_state(State::Null);
    impl_->reset_swr();
    impl_->collector.reset();
    impl_->adec.reset();
    impl_->demux.reset();
    impl_->pipeline.reset();
    impl_->fifo.clear();
    impl_->head = 0;
    impl_->eos = impl_->streaming = impl_->pts_inited = false;
    impl_->opened = impl_->has_audio = false;
    impl_->duration = kClockTimeNone;
}

Result<void> AudioTrackSource::get_block_at(ClockTime source_time, AudioBlock& out) {
    std::lock_guard<std::mutex> guard(impl_->get_mu);
    auto& I = *impl_;
    if (!I.opened) return fail(ErrorCode::InvalidState, "AudioTrackSource: not open");

    const int64_t dur_ns =
        (I.duration.is_valid() && I.duration.nanoseconds() > 0) ? I.duration.nanoseconds()
                                                                : 0;
    const int64_t target_ns = clamp_source_time_ns(
        source_time.is_valid() ? source_time.nanoseconds() : 0, dur_ns);

    if (!I.has_audio) {  // silent clip: report a silent block anchored at T
        out.samples.clear();
        out.frames = kAudioBlockFrames;
        out.pts    = ClockTime(target_ns);
        out.silent = true;
        return ok();
    }

    // Forward-skip fast path: a small forward reposition that is still inside
    // the already-decoded stream needs no demux flush + re-seek - just drop the
    // FIFO prefix. This collapses the prime pre-roll -> main-read double-seek
    // (same clip, ~120 ms apart) into one cheap operation and, crucially, keeps
    // the second seek from ever reaching the demux, avoiding the park-on-EOF
    // race entirely. On a skip failure (e.g. read task parked at EOF) fall
    // through to the full seek path below.
    if (I.pts_inited && !I.eos && target_ns >= I.next_pts_ns &&
        (target_ns - I.next_pts_ns) <= kAudioForwardSkipNs) {
        AVF_INFO(TAG, "[%s] forward-skip t=%lldms from=%lldms",
                 I.name.c_str(), (long long)(target_ns / 1'000'000),
                 (long long)(I.next_pts_ns / 1'000'000));
        if (auto rc = I.skip_to(target_ns); rc) {
            bool eos = false;
            return advance_next_locked(out, eos);
        }
        AVF_INFO(TAG, "[%s] forward-skip failed, falling back to full seek",
                 I.name.c_str());
    }

    // Seek handshake (mirrors VideoTrackSource::get_frame_at): flush the collector,
    // seek the demux to T, wait for the flush to propagate, reset re-chunk state.
    if (I.pipeline->current_state() != State::Playing &&
        I.pipeline->change_state(State::Playing) == StateChangeReturn::Failure) {
        return fail(ErrorCode::Internal, "AudioTrackSource: cannot start decode graph");
    }
    if (I.demux->current_state() != State::Playing) I.demux->change_state(State::Playing);

    const uint32_t seq = ++I.seek_seqnum;
    I.collector->begin_flush();
    I.demux->seek(ClockTime(target_ns), seq);
    // Confirm the seek against the demux's own commit point (bounded), not the
    // FLUSH_STOP event - a lost FLUSH_STOP then times out instead of parking the
    // audio worker forever. FLUSH_STOP still arrives and clears downstream
    // flushing; we additionally clear it here so the decode below never waits on
    // an event that may be lagging.
    if (!I.demux->wait_seek_applied(seq, kAudioSeekTimeoutMs)) {
        AVF_WARN(TAG, "[%s] seek apply timed out seq=%u", I.name.c_str(), seq);
        return fail(ErrorCode::Timeout, "AudioTrackSource: seek timed out");
    }
    I.collector->end_flush();
    AVF_INFO(TAG, "[%s] seek applied seq=%u", I.name.c_str(), seq);
    I.fifo.clear();
    I.head        = 0;
    I.eos         = false;
    I.pts_inited  = false;
    I.streaming   = false;
    I.reset_swr();

    // Trim the decoder's pre-target output (seek-landing slop + AAC priming
    // silence) so the first emitted sample IS source_time, not a leading gap.
    if (auto rc = I.skip_to(target_ns); !rc) return rc;

    bool eos = false;
    auto rc = advance_next_locked(out, eos);  // get_mu already held
    return rc;
}

Result<void> AudioTrackSource::advance_next(AudioBlock& out, bool& reached_eos) {
    std::lock_guard<std::mutex> guard(impl_->get_mu);
    return advance_next_locked(out, reached_eos);
}

Result<void> AudioTrackSource::advance_next_locked(AudioBlock& out, bool& reached_eos) {
    auto& I = *impl_;
    reached_eos = false;
    if (!I.opened) return fail(ErrorCode::InvalidState, "AudioTrackSource: not open");

    if (!I.has_audio) {  // silent clip streams silent blocks forever (AudioTrack bounds it)
        out.samples.clear();
        out.frames = kAudioBlockFrames;
        out.pts    = ClockTime(I.next_pts_ns);
        out.silent = true;
        I.next_pts_ns += frames_to_ns(kAudioBlockFrames);
        return ok();
    }

    if (!I.start_streaming()) {
        return fail(ErrorCode::Internal, "AudioTrackSource: cannot start decode graph");
    }
    if (auto rc = I.fill_fifo(kAudioBlockFrames); !rc) return rc;

    if (I.fifo_frames() == 0 && I.eos) {
        reached_eos = true;
        out = AudioBlock{};
        return ok();
    }
    I.emit_block(out);
    if (I.eos && I.fifo_frames() == 0) reached_eos = true;
    return ok();
}

ClockTime AudioTrackSource::duration() const noexcept { return impl_->duration; }
bool AudioTrackSource::has_audio() const noexcept { return impl_->has_audio; }
const std::string& AudioTrackSource::name() const noexcept { return impl_->name; }

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
