#include "avf/platforms/ffmpeg/ffmpeg_audio_decoder.h"

#include <algorithm>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

#include "avf/core/buffer.h"
#include "avf/core/caps.h"
#include "avf/core/event.h"
#include "avf/core/logger.h"
#include "avf/core/memory.h"
#include "avf/core/message.h"
#include "avf/core/structure.h"

namespace avf {
namespace ffmpeg {

namespace {
const char* const TAG = "avf::ffmpeg::FfmpegAudioDecoder";

// Map an AVF audio caps structure onto an AVCodecID. Returns 0 (AV_CODEC_ID_NONE)
// for unsupported codecs; the caller then fails set_format. Mirrors the caps
// names FfmpegDemux publishes (audio_codec_to_caps_name).
int caps_to_codec_id(const Structure& s) noexcept {
    const std::string& name = s.name();
    if (name == "audio/mpeg") {
        int64_t version = 4;
        if (const auto* v = s.find("mpegversion"); v && v->is<int64_t>()) {
            version = v->as<int64_t>();
        }
        return version == 1 ? AV_CODEC_ID_MP3 : AV_CODEC_ID_AAC;
    }
    if (name == "audio/x-opus")   return AV_CODEC_ID_OPUS;
    if (name == "audio/x-vorbis") return AV_CODEC_ID_VORBIS;
    if (name == "audio/x-flac")   return AV_CODEC_ID_FLAC;
    return AV_CODEC_ID_NONE;
}

}  // namespace

FfmpegAudioDecoder::FfmpegAudioDecoder(std::string name)
    : BaseDecoder(std::move(name)) {
    // BaseDecoder installs a sink event_fn that handles Caps/Eos and passes the
    // rest through. We additionally need FlushStart to drop libavcodec's buffers
    // on seek (otherwise pre-seek samples bleed past the flush). Reinstall a
    // superset handler, same shape as AndroidAudioDecoder.
    if (sink_pad_) {
        sink_pad_->set_event_fn([](Pad* pad, EventPtr event) -> bool {
            auto* self = static_cast<FfmpegAudioDecoder*>(pad->owner());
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
                    if (self->src_pad_) {
                        return self->src_pad_->send_event(std::move(event));
                    }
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

FfmpegAudioDecoder::~FfmpegAudioDecoder() {
    close_codec();
}

Result<void> FfmpegAudioDecoder::set_format(const CapsPtr& caps) {
    if (!caps || caps->is_empty()) {
        AVF_WARN(TAG, "set_format: empty caps");
        return fail(ErrorCode::InvalidArgument, "empty caps");
    }
    const auto& s = caps->structure_at(0);

    if (const auto* r = s.find("rate"); r && r->is<int64_t>()) {
        sample_rate_ = static_cast<int32_t>(r->as<int64_t>());
    }
    if (const auto* c = s.find("channels"); c && c->is<int64_t>()) {
        channels_ = static_cast<int32_t>(c->as<int64_t>());
    }

    // Uncompressed PCM: no libavcodec. Convert the source layout to S16LE on the
    // upstream thread, exactly like the hardware decoder's raw passthrough.
    if (s.name() == "audio/x-raw") {
        raw_passthrough_ = true;
        std::string fmt = "S16LE";
        if (const auto* f = s.find("format"); f && f->is<std::string>()) {
            fmt = f->as<std::string>();
        }
        raw_format_ = pcm_format_from_string(fmt, PcmFormat::S16LE);
        AVF_INFO(TAG, "set_format: raw PCM passthrough fmt=%s rate=%d ch=%d",
                 fmt.c_str(), sample_rate_, channels_);
        emit_raw_caps_once();
        return ok();
    }

    codec_id_ = caps_to_codec_id(s);
    if (codec_id_ == AV_CODEC_ID_NONE) {
        return fail(ErrorCode::NotSupported, "unsupported audio codec");
    }

    if (const auto* cd = s.find("codec_data"); cd && cd->is<std::string>()) {
        const auto& bytes = cd->as<std::string>();
        const auto* p = reinterpret_cast<const uint8_t*>(bytes.data());
        codec_data_.assign(p, p + bytes.size());
        AVF_INFO(TAG, "set_format: codec_data %zuB", codec_data_.size());
    }

    AVF_INFO(TAG, "set_format: codec_id=%d rate=%d ch=%d",
             codec_id_, sample_rate_, channels_);

    // Open the codec now (caps carry everything libavcodec needs) and publish
    // raw output caps so the downstream sink can open its stream during PAUSED.
    if (!open_codec()) {
        return fail(ErrorCode::NotSupported, "avcodec open failed");
    }
    emit_raw_caps_once();
    return ok();
}

void FfmpegAudioDecoder::emit_raw_caps_once() {
    if (emitted_raw_caps_ || !src_pad_ || sample_rate_ <= 0 || channels_ <= 0) {
        return;
    }
    Structure raw("audio/x-raw");
    raw.set("format",   Value(std::string("S16LE")));
    raw.set("rate",     Value(static_cast<int64_t>(sample_rate_)));
    raw.set("channels", Value(static_cast<int64_t>(channels_)));
    raw.set("layout",   Value(std::string("interleaved")));
    src_pad_->set_current_caps(Caps::from_structure(std::move(raw)));
    src_pad_->send_event(Event::make_caps(src_pad_->current_caps()));
    emitted_raw_caps_ = true;
}

bool FfmpegAudioDecoder::open_codec() {
    std::lock_guard<std::mutex> lk(codec_mu_);
    if (ctx_) return true;
    if (raw_passthrough_ || codec_id_ == AV_CODEC_ID_NONE) return false;

    const AVCodec* codec = avcodec_find_decoder(static_cast<AVCodecID>(codec_id_));
    if (!codec) {
        AVF_WARN(TAG, "avcodec_find_decoder(%d) failed", codec_id_);
        return false;
    }
    ctx_ = avcodec_alloc_context3(codec);
    if (!ctx_) return false;

    ctx_->sample_rate = sample_rate_;
    if (channels_ > 0) {
        av_channel_layout_default(&ctx_->ch_layout, channels_);
    }
    // pts propagate through in microseconds so emit_frame can read frame->pts.
    ctx_->pkt_timebase = AVRational{1, 1'000'000};

    if (!codec_data_.empty()) {
        ctx_->extradata = static_cast<uint8_t*>(
            av_mallocz(codec_data_.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!ctx_->extradata) {
            avcodec_free_context(&ctx_);
            return false;
        }
        std::memcpy(ctx_->extradata, codec_data_.data(), codec_data_.size());
        ctx_->extradata_size = static_cast<int>(codec_data_.size());
    }

    if (avcodec_open2(ctx_, codec, nullptr) < 0) {
        AVF_WARN(TAG, "avcodec_open2 failed (codec_id=%d)", codec_id_);
        avcodec_free_context(&ctx_);
        return false;
    }

    if (!pkt_)   pkt_   = av_packet_alloc();
    if (!frame_) frame_ = av_frame_alloc();
    swr_in_fmt_ = -1;
    AVF_INFO(TAG, "codec opened: %s", codec->name);
    return true;
}

void FfmpegAudioDecoder::close_codec() {
    std::lock_guard<std::mutex> lk(codec_mu_);
    if (swr_)   swr_free(&swr_);
    if (frame_) av_frame_free(&frame_);
    if (pkt_)   av_packet_free(&pkt_);
    if (ctx_)   avcodec_free_context(&ctx_);
    swr_in_fmt_ = -1;
}

StateChangeReturn FfmpegAudioDecoder::change_state_ready_to_paused() {
    if (raw_passthrough_) return StateChangeReturn::Success;
    if (codec_id_ == AV_CODEC_ID_NONE) return StateChangeReturn::Async;
    if (!open_codec()) return StateChangeReturn::Failure;
    return StateChangeReturn::Success;
}

StateChangeReturn FfmpegAudioDecoder::change_state_paused_to_ready() {
    close_codec();
    return StateChangeReturn::Success;
}

void FfmpegAudioDecoder::handle_flush_start() {
    std::lock_guard<std::mutex> lk(codec_mu_);
    if (ctx_) avcodec_flush_buffers(ctx_);
    if (swr_) swr_free(&swr_);
    swr_in_fmt_ = -1;
    pts_inited_ = false;
}

FlowReturn FfmpegAudioDecoder::handle_frame(const BufferPtr& packet) {
    if (raw_passthrough_) return handle_raw_pcm(packet);
    if (!ctx_ && !open_codec()) return FlowReturn::NotNegotiated;
    if (!packet || packet->memory_count() == 0) return FlowReturn::Ok;

    std::lock_guard<std::mutex> lk(codec_mu_);
    if (!ctx_ || !pkt_) return FlowReturn::Flushing;

    // Gather the (possibly multi-memory) packet payload contiguously.
    std::vector<uint8_t> buf;
    buf.reserve(packet->total_size() + AV_INPUT_BUFFER_PADDING_SIZE);
    for (size_t i = 0; i < packet->memory_count(); ++i) {
        const auto& mem = packet->memory_at(i);
        if (!mem) continue;
        MapInfo info{};
        if (!const_cast<Memory*>(mem.get())->map(MapMode::Read, &info)) continue;
        const auto* b = static_cast<const uint8_t*>(info.data);
        buf.insert(buf.end(), b, b + info.size);
        const_cast<Memory*>(mem.get())->unmap(&info);
    }
    if (buf.empty()) return FlowReturn::Ok;
    buf.resize(buf.size() + AV_INPUT_BUFFER_PADDING_SIZE, 0);

    av_packet_unref(pkt_);
    pkt_->data = buf.data();
    pkt_->size = static_cast<int>(buf.size() - AV_INPUT_BUFFER_PADDING_SIZE);
    pkt_->pts  = packet->pts.is_valid() ? packet->pts.microseconds() : AV_NOPTS_VALUE;
    pkt_->dts  = pkt_->pts;

    return decode_and_emit(pkt_);
}

FlowReturn FfmpegAudioDecoder::decode_and_emit(AVPacket* pkt) {
    const int sret = avcodec_send_packet(ctx_, pkt);
    if (sret < 0 && sret != AVERROR(EAGAIN) && sret != AVERROR_EOF) {
        AVF_WARN(TAG, "avcodec_send_packet failed: %d", sret);
        return FlowReturn::Error;
    }
    for (;;) {
        const int rret = avcodec_receive_frame(ctx_, frame_);
        if (rret == AVERROR(EAGAIN) || rret == AVERROR_EOF) break;
        if (rret < 0) {
            AVF_WARN(TAG, "avcodec_receive_frame failed: %d", rret);
            return FlowReturn::Error;
        }
        const FlowReturn fr = emit_frame(frame_);
        av_frame_unref(frame_);
        if (fr != FlowReturn::Ok) return fr;
    }
    return FlowReturn::Ok;
}

FlowReturn FfmpegAudioDecoder::emit_frame(AVFrame* frame) {
    const int in_ch = frame->ch_layout.nb_channels > 0
                          ? frame->ch_layout.nb_channels
                          : channels_;
    if (in_ch <= 0 || frame->nb_samples <= 0) return FlowReturn::Ok;

    // (Re)build the resampler when the decoded sample format first appears or
    // changes. Same rate + channel layout in/out — we only convert the sample
    // format to canonical S16 interleaved; AudioTrackSource does 48k/stereo.
    if (!swr_ || swr_in_fmt_ != frame->format) {
        if (swr_) swr_free(&swr_);
        AVChannelLayout out_layout;
        av_channel_layout_default(&out_layout, in_ch);
        const int rc = swr_alloc_set_opts2(
            &swr_, &out_layout, AV_SAMPLE_FMT_S16, frame->sample_rate,
            &frame->ch_layout, static_cast<AVSampleFormat>(frame->format),
            frame->sample_rate, 0, nullptr);
        av_channel_layout_uninit(&out_layout);
        if (rc < 0 || !swr_ || swr_init(swr_) < 0) {
            AVF_WARN(TAG, "swr init failed (fmt=%d)", frame->format);
            if (swr_) swr_free(&swr_);
            return FlowReturn::Error;
        }
        swr_in_fmt_ = frame->format;
    }

    const int max_out = frame->nb_samples;  // no rate change => 1:1 sample count
    const size_t nbytes = static_cast<size_t>(max_out) * in_ch * sizeof(int16_t);
    auto out = Buffer::create_allocated(nbytes);
    if (!out || out->memory_count() == 0) return FlowReturn::Error;

    MapInfo info{};
    if (!out->memory_at(0)->map(MapMode::Write, &info) || !info.data) {
        return FlowReturn::Error;
    }
    auto* dst = static_cast<uint8_t*>(info.data);
    const int got = swr_convert(swr_, &dst, max_out,
                                const_cast<const uint8_t**>(frame->extended_data),
                                frame->nb_samples);
    out->memory_at(0)->unmap(&info);
    if (got <= 0) return FlowReturn::Ok;

    // Establish this frame's start pts (ns): prefer the decoder's best-effort
    // timestamp (then the raw pts), both in pkt_timebase (microseconds). A
    // correct pts here is load-bearing: AudioTrackSource::skip_to lands a seek
    // by comparing target_ns against the FIRST decoded block's pts, so a wrong
    // value (e.g. a from-zero fallback after a mid-stream seek) mis-trims. The
    // running counter is only a last resort for decoders that emit no pts at all.
    const int64_t ts = frame->best_effort_timestamp != AV_NOPTS_VALUE
                           ? frame->best_effort_timestamp
                           : frame->pts;
    int64_t start_ns;
    if (ts != AV_NOPTS_VALUE) {
        start_ns = ts * 1000;
        next_pts_ns_ = start_ns;
        pts_inited_ = true;
    } else {
        start_ns = pts_inited_ ? next_pts_ns_ : 0;
        pts_inited_ = true;
    }

    // Advance the running pts to the end of this frame (used only as the
    // no-timestamp fallback for the next frame). Encoder-delay / seek landing
    // is NOT trimmed here: AudioTrackSource::skip_to is the single pts-based
    // landing authority (parity with the hardware AndroidAudioDecoder). Adding a
    // second, sample-count trim here would double-correct on containers whose
    // edit list already accounts for the delay in the pts.
    next_pts_ns_ = start_ns +
                   static_cast<int64_t>(got) * 1'000'000'000LL / frame->sample_rate;

    // swr may emit fewer samples than the upper bound; downstream derives the
    // frame count from the buffer's byte size, so ship exactly `got` samples.
    if (got < max_out) {
        const size_t keep = static_cast<size_t>(got) * in_ch * sizeof(int16_t);
        auto exact = Buffer::create_allocated(keep);
        if (!exact || exact->memory_count() == 0) return FlowReturn::Error;
        MapInfo si{}, di{};
        if (out->memory_at(0)->map(MapMode::Read, &si) &&
            exact->memory_at(0)->map(MapMode::Write, &di) && si.data && di.data) {
            std::memcpy(di.data, si.data, keep);
        }
        if (si.data) out->memory_at(0)->unmap(&si);
        if (di.data) exact->memory_at(0)->unmap(&di);
        exact->pts = ClockTime(start_ns);
        return finish_frame(std::move(exact));
    }

    out->pts = ClockTime(start_ns);
    return finish_frame(std::move(out));
}

FlowReturn FfmpegAudioDecoder::handle_raw_pcm(const BufferPtr& packet) {
    if (!packet || packet->memory_count() == 0) return FlowReturn::Ok;
    std::vector<uint8_t> src;
    src.reserve(packet->total_size());
    for (size_t i = 0; i < packet->memory_count(); ++i) {
        const auto& mem = packet->memory_at(i);
        if (!mem) continue;
        MapInfo info{};
        if (!const_cast<Memory*>(mem.get())->map(MapMode::Read, &info)) continue;
        const auto* b = static_cast<const uint8_t*>(info.data);
        src.insert(src.end(), b, b + info.size);
        const_cast<Memory*>(mem.get())->unmap(&info);
    }
    if (src.empty()) return FlowReturn::Ok;

    std::vector<int16_t> pcm;
    pcm_to_s16le(raw_format_, src.data(), src.size(), pcm);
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
    return finish_frame(std::move(out));
}

Result<void> FfmpegAudioDecoder::drain() {
    if (raw_passthrough_) return ok();
    std::lock_guard<std::mutex> lk(codec_mu_);
    if (!ctx_) return ok();
    // Flush the decoder: send a null packet and drain remaining frames. EOS is
    // forwarded downstream by the sink event handler after drain() returns.
    (void)decode_and_emit(nullptr);
    return ok();
}

}  // namespace ffmpeg
}  // namespace avf
