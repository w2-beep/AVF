#include "avf/platforms/ffmpeg/ffmpeg_mux_sink.h"

#include <algorithm>
#include <chrono>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>   // AVPacket, AV_PKT_FLAG_KEY, AV_INPUT_BUFFER_PADDING_SIZE, codec ids
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/avutil.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
}

#include "avf/core/buffer.h"
#include "avf/core/event.h"
#include "avf/core/logger.h"
#include "avf/core/memory.h"

namespace avf {
const char* const TAG = "avf::ffmpeg::FfmpegMuxSink";

namespace ffmpeg {

namespace {

// Gather a (possibly multi-chunk) Buffer into one contiguous byte vector.
std::vector<uint8_t> gather_bytes(const BufferPtr& buffer) {
    std::vector<uint8_t> out;
    if (!buffer) return out;
    out.reserve(buffer->total_size());
    for (size_t i = 0; i < buffer->memory_count(); ++i) {
        const auto& mem = buffer->memory_at(i);
        if (!mem) continue;
        MapInfo info{};
        if (!const_cast<Memory*>(mem.get())->map(MapMode::Read, &info) ||
            !info.data || info.size == 0) {
            continue;
        }
        const auto* p = static_cast<const uint8_t*>(info.data);
        out.insert(out.end(), p, p + info.size);
        const_cast<Memory*>(mem.get())->unmap(&info);
    }
    return out;
}

// Annex-B NAL unit (payload only, start code stripped).
struct Nal {
    const uint8_t* data = nullptr;
    size_t         size = 0;
};

// Find the next Annex-B start code (00 00 01 or 00 00 00 01) at or after `from`.
size_t find_start_code(const uint8_t* d, size_t len, size_t from, int* sc_len) {
    for (size_t i = from; i + 3 <= len; ++i) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            *sc_len = (i > 0 && d[i - 1] == 0) ? 4 : 3;
            return (*sc_len == 4) ? i - 1 : i;
        }
    }
    return len;
}

std::vector<Nal> split_annexb(const uint8_t* d, size_t len) {
    std::vector<Nal> nals;
    int    sc_len = 0;
    size_t pos    = find_start_code(d, len, 0, &sc_len);
    while (pos < len) {
        const size_t nal_start = pos + sc_len;
        int          next_sc   = 0;
        const size_t next      = find_start_code(d, len, nal_start, &next_sc);
        if (next > nal_start) {
            nals.push_back(Nal{d + nal_start, next - nal_start});
        }
        pos    = next;
        sc_len = next_sc;
    }
    return nals;
}

constexpr int kNalSps     = 7;
constexpr int kNalPps     = 8;
constexpr int kHevcNalVps = 32;
constexpr int kHevcNalSps = 33;
constexpr int kHevcNalPps = 34;

void put_be16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
    v.push_back(static_cast<uint8_t>(x & 0xFF));
}
void put_be32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>((x >> 24) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 16) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
    v.push_back(static_cast<uint8_t>(x & 0xFF));
}

std::vector<uint8_t> build_avcc(const uint8_t* csd, size_t csd_size) {
    auto nals = split_annexb(csd, csd_size);
    std::vector<Nal> sps, pps;
    for (const auto& n : nals) {
        if (n.size == 0) continue;
        const int type = n.data[0] & 0x1F;
        if (type == kNalSps) sps.push_back(n);
        else if (type == kNalPps) pps.push_back(n);
    }
    if (sps.empty() || sps[0].size < 4) return {};

    std::vector<uint8_t> avcc;
    avcc.push_back(1);
    avcc.push_back(sps[0].data[1]);
    avcc.push_back(sps[0].data[2]);
    avcc.push_back(sps[0].data[3]);
    avcc.push_back(0xFF);
    avcc.push_back(static_cast<uint8_t>(0xE0 | (sps.size() & 0x1F)));
    for (const auto& s : sps) {
        put_be16(avcc, static_cast<uint16_t>(s.size));
        avcc.insert(avcc.end(), s.data, s.data + s.size);
    }
    avcc.push_back(static_cast<uint8_t>(pps.size()));
    for (const auto& p : pps) {
        put_be16(avcc, static_cast<uint16_t>(p.size));
        avcc.insert(avcc.end(), p.data, p.data + p.size);
    }
    return avcc;
}

std::vector<uint8_t> ebsp_to_rbsp(const uint8_t* d, size_t n) {
    std::vector<uint8_t> r;
    r.reserve(n);
    int zeros = 0;
    for (size_t i = 0; i < n; ++i) {
        if (zeros >= 2 && d[i] == 0x03 && i + 1 < n && d[i + 1] <= 0x03) {
            zeros = 0;
            continue;
        }
        r.push_back(d[i]);
        zeros = (d[i] == 0) ? zeros + 1 : 0;
    }
    return r;
}

std::vector<uint8_t> build_hvcc(const uint8_t* csd, size_t csd_size) {
    auto nals = split_annexb(csd, csd_size);
    std::vector<Nal> vps, sps, pps;
    for (const auto& n : nals) {
        if (n.size < 2) continue;
        const int type = (n.data[0] >> 1) & 0x3F;
        if (type == kHevcNalVps) vps.push_back(n);
        else if (type == kHevcNalSps) sps.push_back(n);
        else if (type == kHevcNalPps) pps.push_back(n);
    }
    if (sps.empty()) return {};

    const auto rbsp = ebsp_to_rbsp(sps[0].data, sps[0].size);
    if (rbsp.size() < 15) return {};
    const uint8_t b2 = rbsp[2];
    const int max_sub_layers_minus1 = (b2 >> 1) & 0x07;
    const int temporal_id_nested    = b2 & 0x01;
    const int num_temporal_layers   = max_sub_layers_minus1 + 1;
    const uint8_t* ptl = &rbsp[3];

    std::vector<uint8_t> h;
    h.push_back(1);
    for (int i = 0; i < 12; ++i) h.push_back(ptl[i]);
    h.push_back(0xF0); h.push_back(0x00);
    h.push_back(0xFC);
    h.push_back(0xFC | 0x01);
    h.push_back(0xF8);
    h.push_back(0xF8);
    h.push_back(0x00); h.push_back(0x00);
    h.push_back(static_cast<uint8_t>(((num_temporal_layers & 0x07) << 3) |
                                     ((temporal_id_nested & 0x01) << 2) | 0x03));

    const uint8_t num_arrays = static_cast<uint8_t>(
        (vps.empty() ? 0 : 1) + (sps.empty() ? 0 : 1) + (pps.empty() ? 0 : 1));
    h.push_back(num_arrays);

    auto put_array = [&](int nal_type, const std::vector<Nal>& arr) {
        if (arr.empty()) return;
        h.push_back(static_cast<uint8_t>(0x80 | (nal_type & 0x3F)));
        put_be16(h, static_cast<uint16_t>(arr.size()));
        for (const auto& n : arr) {
            put_be16(h, static_cast<uint16_t>(n.size));
            h.insert(h.end(), n.data, n.data + n.size);
        }
    };
    put_array(kHevcNalVps, vps);
    put_array(kHevcNalSps, sps);
    put_array(kHevcNalPps, pps);
    return h;
}

std::vector<uint8_t> annexb_to_avcc(const uint8_t* d, size_t len) {
    std::vector<uint8_t> out;
    out.reserve(len + 16);
    for (const auto& n : split_annexb(d, len)) {
        if (n.size == 0) continue;
        put_be32(out, static_cast<uint32_t>(n.size));
        out.insert(out.end(), n.data, n.data + n.size);
    }
    return out;
}

std::string averr(int err) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(err, buf, sizeof(buf));
    return std::string(buf);
}

}  // namespace

// ---------------------------------------------------------------------------
// FfmpegMuxSink
// ---------------------------------------------------------------------------
FfmpegMuxSink::FfmpegMuxSink(std::string name) : Element(std::move(name)) {
    // Pads are added lazily — only the streams whose set_*_format() was called
    // are exposed. Without an enabled stream a sink pad would have no role.
}

FfmpegMuxSink::~FfmpegMuxSink() {
    // Make sure the writer thread is gone before tearing down libav state.
    writer_stop_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(mu_);
        writer_cv_.notify_all();
        producer_cv_.notify_all();
    }
    if (writer_thread_.joinable()) writer_thread_.join();

    if (fmt_ctx_) {
        if (fmt_ctx_->pb && !(fmt_ctx_->oformat->flags & AVFMT_NOFILE)) {
            avio_closep(&fmt_ctx_->pb);
        }
        avformat_free_context(fmt_ctx_);
        fmt_ctx_ = nullptr;
    }
}

std::string FfmpegMuxSink::error_message() const {
    std::lock_guard<std::mutex> lk(error_mu_);
    return error_;
}

void FfmpegMuxSink::set_video_format(std::string mime, int width, int height,
                                     int fps) {
    video_.enabled = true;
    video_.kind    = StreamKind::Video;
    video_.mime    = std::move(mime);
    video_.width   = width;
    video_.height  = height;
    video_.fps     = fps > 0 ? fps : 30;
    if (!video_pad_) {
        video_pad_ = add_pad("video_sink", PadDirection::Sink);
        video_pad_->set_chain_fn(&FfmpegMuxSink::on_chain_video);
        video_pad_->set_event_fn(&FfmpegMuxSink::on_event_video);
    }
}

void FfmpegMuxSink::set_audio_format(std::string mime, int sample_rate, int channels) {
    audio_.enabled     = true;
    audio_.kind        = StreamKind::Audio;
    audio_.mime        = std::move(mime);
    audio_.sample_rate = sample_rate;
    audio_.channels    = channels;
    if (!audio_pad_) {
        audio_pad_ = add_pad("audio_sink", PadDirection::Sink);
        audio_pad_->set_chain_fn(&FfmpegMuxSink::on_chain_audio);
        audio_pad_->set_event_fn(&FfmpegMuxSink::on_event_audio);
    }
}

// ---------------------------------------------------------------------------
// State (writer thread lifecycle)
// ---------------------------------------------------------------------------
StateChangeReturn FfmpegMuxSink::change_state_paused_to_playing() {
    if (!writer_running_.load(std::memory_order_acquire)) {
        writer_stop_.store(false, std::memory_order_release);
        writer_thread_ = std::thread([this] { writer_loop_(); });
        writer_running_.store(true, std::memory_order_release);
    }
    return StateChangeReturn::Success;
}

StateChangeReturn FfmpegMuxSink::change_state_playing_to_paused() {
    return StateChangeReturn::Success;
}

StateChangeReturn FfmpegMuxSink::change_state_paused_to_ready() {
    writer_stop_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(mu_);
        writer_cv_.notify_all();
        producer_cv_.notify_all();
    }
    if (writer_thread_.joinable()) writer_thread_.join();
    writer_running_.store(false, std::memory_order_release);
    return StateChangeReturn::Success;
}

// ---------------------------------------------------------------------------
// Pad callbacks (run on producer encoder's output task)
// ---------------------------------------------------------------------------
FlowReturn FfmpegMuxSink::on_chain_video(Pad* pad, BufferPtr buffer) {
    auto* self = static_cast<FfmpegMuxSink*>(pad->owner());
    return self->handle_buffer(StreamKind::Video, buffer);
}
FlowReturn FfmpegMuxSink::on_chain_audio(Pad* pad, BufferPtr buffer) {
    auto* self = static_cast<FfmpegMuxSink*>(pad->owner());
    return self->handle_buffer(StreamKind::Audio, buffer);
}
bool FfmpegMuxSink::on_event_video(Pad* pad, EventPtr event) {
    auto* self = static_cast<FfmpegMuxSink*>(pad->owner());
    if (!event) return false;
    if (event->type() == EventType::Eos) {
        self->mark_eos(StreamKind::Video);
    }
    return true;
}
bool FfmpegMuxSink::on_event_audio(Pad* pad, EventPtr event) {
    auto* self = static_cast<FfmpegMuxSink*>(pad->owner());
    if (!event) return false;
    if (event->type() == EventType::Eos) {
        self->mark_eos(StreamKind::Audio);
    }
    return true;
}

FlowReturn FfmpegMuxSink::handle_buffer(StreamKind kind, const BufferPtr& buffer) {
    if (!buffer || buffer->memory_count() == 0) return FlowReturn::Ok;
    if (failed_.load(std::memory_order_acquire) ||
        finished_.load(std::memory_order_acquire)) {
        return FlowReturn::Ok;
    }
    const bool is_config =
        (buffer->flags & static_cast<uint32_t>(BufferFlag::HeaderConfig)) != 0;
    if (is_config) {
        std::lock_guard<std::mutex> lk(mu_);
        const auto rc = handle_codec_config_locked(kind, buffer);
        // Header may now be writeable — wake writer either way.
        writer_cv_.notify_all();
        return rc;
    }

    // Build the queued packet OUTSIDE the lock (the byte-format conversion can
    // be non-trivial and we don't want to block the other producer on it).
    const auto bytes = gather_bytes(buffer);
    QueuedPacket pkt;
    if (kind == StreamKind::Video) {
        pkt.data = annexb_to_avcc(bytes.data(), bytes.size());
        if (pkt.data.empty()) return FlowReturn::Ok;
    } else {
        pkt.data = bytes;
        if (pkt.data.empty()) return FlowReturn::Ok;
    }
    pkt.pts_us = buffer->pts.is_valid() ? buffer->pts.nanoseconds() / 1000 : 0;
    pkt.dts_us = pkt.pts_us;   // no B-frames — PTS == DTS
    pkt.keyframe =
        (buffer->flags & static_cast<uint32_t>(BufferFlag::KeyUnit)) != 0;

    return enqueue_packet(kind, std::move(pkt));
}

FlowReturn FfmpegMuxSink::handle_codec_config_locked(StreamKind kind,
                                                      const BufferPtr& buffer) {
    auto& s = ctx(kind);
    if (!s.extradata.empty()) return FlowReturn::Ok;  // already captured

    const auto bytes = gather_bytes(buffer);
    if (bytes.empty()) {
        fail("codec-config buffer is empty");
        return FlowReturn::Error;
    }
    if (kind == StreamKind::Video) {
        // Build avcC / hvcC from Annex-B csd (see ADR-0009 / commentary above).
        const bool hevc = (s.mime == "video/hevc");
        s.extradata = hevc ? build_hvcc(bytes.data(), bytes.size())
                           : build_avcc(bytes.data(), bytes.size());
        if (s.extradata.empty()) {
            fail(std::string("failed to build ") + (hevc ? "hvcC" : "avcC") +
                 " from video codec-config");
            return FlowReturn::Error;
        }
        AVF_INFO(TAG, "video csd captured: csd=%zuB extradata=%zuB",
                 bytes.size(), s.extradata.size());
    } else {
        // AAC csd-0 IS the AudioSpecificConfig — copy verbatim.
        s.extradata = bytes;
        AVF_INFO(TAG, "audio csd captured: %zuB", s.extradata.size());
    }
    return FlowReturn::Ok;
}

FlowReturn FfmpegMuxSink::enqueue_packet(StreamKind kind, QueuedPacket pkt) {
    std::unique_lock<std::mutex> lk(mu_);
    auto& s = ctx(kind);
    auto& o = other(kind);

    // Bounded lead window + queue cap. Park here until either:
    //   (a) we're allowed to enqueue, or
    //   (b) the muxer is being torn down / has failed.
    while (!writer_stop_.load(std::memory_order_acquire) &&
           !failed_.load(std::memory_order_acquire)) {
        const bool too_many =
            s.queue.size() >= max_queue_packets_;
        const bool other_active = o.enabled && !o.eos_received;
        const bool too_far_ahead =
            other_active &&
            o.last_written_pts_us != INT64_MIN &&
            pkt.pts_us > o.last_written_pts_us + lead_window_us_;
        if (!too_many && !too_far_ahead) break;
        producer_cv_.wait(lk);
    }
    if (writer_stop_.load(std::memory_order_acquire) ||
        failed_.load(std::memory_order_acquire)) {
        return FlowReturn::Flushing;
    }

    if (pkt.pts_us > s.last_queued_pts_us) s.last_queued_pts_us = pkt.pts_us;
    s.queue.push_back(std::move(pkt));
    writer_cv_.notify_one();
    return FlowReturn::Ok;
}

void FfmpegMuxSink::mark_eos(StreamKind kind) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        ctx(kind).eos_received = true;
        AVF_INFO(TAG, "EOS received on %s sink",
                 kind == StreamKind::Video ? "video" : "audio");
        writer_cv_.notify_all();
        producer_cv_.notify_all();   // unblock the OTHER stream's lead-window wait
    }
}

// ---------------------------------------------------------------------------
// Writer thread
// ---------------------------------------------------------------------------
bool FfmpegMuxSink::ensure_open_locked() {
    if (header_written_) return true;
    if (video_.enabled && video_.extradata.empty()) return false;
    if (audio_.enabled && audio_.extradata.empty()) return false;
    return open_output_locked();
}

bool FfmpegMuxSink::open_output_locked() {
    int ret = avformat_alloc_output_context2(&fmt_ctx_, nullptr, "mp4", url_.c_str());
    if (ret < 0 || !fmt_ctx_) {
        fail("avformat_alloc_output_context2: " + averr(ret));
        return false;
    }

    auto add_stream = [&](StreamCtx& s) -> bool {
        if (!s.enabled) return true;
        s.av_stream = avformat_new_stream(fmt_ctx_, nullptr);
        if (!s.av_stream) {
            fail("avformat_new_stream failed");
            return false;
        }
        s.av_stream->time_base = AVRational{1, 1'000'000};   // microseconds
        AVCodecParameters* par = s.av_stream->codecpar;
        if (s.kind == StreamKind::Video) {
            par->codec_type = AVMEDIA_TYPE_VIDEO;
            par->codec_id   = (s.mime == "video/hevc") ? AV_CODEC_ID_HEVC
                                                       : AV_CODEC_ID_H264;
            par->width  = s.width;
            par->height = s.height;
        } else {
            par->codec_type   = AVMEDIA_TYPE_AUDIO;
            par->codec_id     = AV_CODEC_ID_AAC;
            par->sample_rate  = s.sample_rate;
            // The default layout for N channels keeps libavformat happy without
            // pulling AV_CHANNEL_LAYOUT_STEREO's brace-init macro into a C++
            // assignment expression.
            av_channel_layout_default(&par->ch_layout, s.channels);
            par->profile      = AV_PROFILE_AAC_LOW;
            par->format       = AV_SAMPLE_FMT_S16;
            par->frame_size   = 1024;
        }
        const int extra_size = static_cast<int>(s.extradata.size());
        par->extradata = static_cast<uint8_t*>(
            av_mallocz(extra_size + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!par->extradata) {
            fail("av_mallocz extradata failed");
            return false;
        }
        std::memcpy(par->extradata, s.extradata.data(), extra_size);
        par->extradata_size = extra_size;
        s.stream_index = s.av_stream->index;
        return true;
    };
    if (!add_stream(video_)) return false;
    if (!add_stream(audio_)) return false;

    if (!(fmt_ctx_->oformat->flags & AVFMT_NOFILE)) {
        // READ_WRITE for +faststart's relocation pass (read-back of mdat).
        ret = avio_open(&fmt_ctx_->pb, url_.c_str(), AVIO_FLAG_READ_WRITE);
        if (ret < 0) {
            fail("avio_open(" + url_ + "): " + averr(ret));
            return false;
        }
    }

    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "movflags", "+faststart", 0);
    ret = avformat_write_header(fmt_ctx_, &opts);
    av_dict_free(&opts);
    if (ret < 0) {
        fail("avformat_write_header: " + averr(ret));
        return false;
    }
    header_written_ = true;
    AVF_INFO(TAG, "output opened: %s (video=%s audio=%s)",
             url_.c_str(),
             video_.enabled ? "on" : "off",
             audio_.enabled ? "on" : "off");
    return true;
}

void FfmpegMuxSink::writer_loop_() {
    AVF_INFO(TAG, "writer thread started");
    for (;;) {
        QueuedPacket pkt;
        StreamCtx*   chosen = nullptr;

        {
            std::unique_lock<std::mutex> lk(mu_);
            writer_cv_.wait(lk, [this] {
                if (writer_stop_.load(std::memory_order_acquire)) return true;
                if (failed_.load(std::memory_order_acquire)) return true;
                if (!header_written_ && !ensure_open_locked()) {
                    // Not enough info yet; sleep a bit but still react to stop.
                    return false;
                }
                if (!header_written_) return false;

                // Anything to write? Or are we done?
                const bool v_has = video_.enabled && !video_.queue.empty();
                const bool a_has = audio_.enabled && !audio_.queue.empty();
                if (v_has || a_has) return true;

                const bool v_done = !video_.enabled || (video_.eos_received && video_.queue.empty());
                const bool a_done = !audio_.enabled || (audio_.eos_received && audio_.queue.empty());
                return v_done && a_done;
            });

            if (writer_stop_.load(std::memory_order_acquire) ||
                failed_.load(std::memory_order_acquire)) {
                break;
            }

            const bool v_has = video_.enabled && !video_.queue.empty();
            const bool a_has = audio_.enabled && !audio_.queue.empty();
            const bool v_done = !video_.enabled || (video_.eos_received && video_.queue.empty());
            const bool a_done = !audio_.enabled || (audio_.eos_received && audio_.queue.empty());

            if (!v_has && !a_has) {
                if (v_done && a_done) {
                    finalize_locked();
                    break;
                }
                continue;
            }

            // Pick which stream to write next.
            if (v_has && a_has) {
                chosen = (video_.queue.front().pts_us <= audio_.queue.front().pts_us)
                            ? &video_ : &audio_;
            } else if (v_has) {
                // Only video has packets: write if audio is done OR audio has
                // caught up to within the lead window. Otherwise wait — that
                // way we don't emit a long video-only run that the audio
                // stream couldn't possibly interleave into later.
                const bool audio_active = audio_.enabled && !audio_.eos_received;
                const bool within_window =
                    !audio_active ||
                    audio_.last_written_pts_us == INT64_MIN ||
                    video_.queue.front().pts_us <=
                        audio_.last_written_pts_us + lead_window_us_;
                if (!within_window) {
                    // Wait briefly for audio to catch up; spurious-wake-tolerant.
                    writer_cv_.wait_for(lk, std::chrono::milliseconds(20));
                    continue;
                }
                chosen = &video_;
            } else {
                const bool video_active = video_.enabled && !video_.eos_received;
                const bool within_window =
                    !video_active ||
                    video_.last_written_pts_us == INT64_MIN ||
                    audio_.queue.front().pts_us <=
                        video_.last_written_pts_us + lead_window_us_;
                if (!within_window) {
                    writer_cv_.wait_for(lk, std::chrono::milliseconds(20));
                    continue;
                }
                chosen = &audio_;
            }
            // Pop the packet under the lock; av_interleaved_write_frame happens
            // outside the lock so producers are not blocked on the libav call.
            pkt = std::move(chosen->queue.front());
            chosen->queue.pop_front();
        }

        // Build the AVPacket.
        AVPacket* avpkt = av_packet_alloc();
        if (!avpkt) {
            fail("av_packet_alloc failed");
            break;
        }
        if (av_new_packet(avpkt, static_cast<int>(pkt.data.size())) < 0) {
            av_packet_free(&avpkt);
            fail("av_new_packet failed");
            break;
        }
        std::memcpy(avpkt->data, pkt.data.data(), pkt.data.size());
        avpkt->stream_index = chosen->stream_index;
        avpkt->pts = pkt.pts_us;
        avpkt->dts = pkt.dts_us;
        if (pkt.keyframe) avpkt->flags |= AV_PKT_FLAG_KEY;

        // Our packet timestamps are in MICROSECONDS. avformat_write_header()
        // rewrites each stream's time_base for mp4/mov (audio → 1/sample_rate,
        // e.g. 1/48000; video → its own timescale), so writing the raw µs value
        // would make the muxer interpret 10s as 10e6/48000 ≈ 208s. Rescale from
        // the fixed source time_base to the stream's post-header time_base.
        constexpr AVRational kSrcTb{1, 1'000'000};
        av_packet_rescale_ts(avpkt, kSrcTb, chosen->av_stream->time_base);

        const int ret = av_interleaved_write_frame(fmt_ctx_, avpkt);
        av_packet_free(&avpkt);

        {
            std::lock_guard<std::mutex> lk(mu_);
            if (ret < 0) {
                fail("av_interleaved_write_frame: " + averr(ret));
                producer_cv_.notify_all();
                break;
            }
            if (pkt.pts_us > chosen->last_written_pts_us) {
                chosen->last_written_pts_us = pkt.pts_us;
            }
            // The OTHER stream's lead-window wait might have been holding
            // because of THIS stream's last_written advancing — wake them all.
            producer_cv_.notify_all();
        }
    }
    AVF_INFO(TAG, "writer thread exiting");
}

void FfmpegMuxSink::finalize_locked() {
    if (finished_.load(std::memory_order_acquire) ||
        failed_.load(std::memory_order_acquire)) {
        return;
    }
    if (!header_written_ || !fmt_ctx_) {
        fail("EOS before any frame written");
        return;
    }
    const int ret = av_write_trailer(fmt_ctx_);
    if (ret < 0) {
        fail("av_write_trailer: " + averr(ret));
        return;
    }
    if (fmt_ctx_->pb && !(fmt_ctx_->oformat->flags & AVFMT_NOFILE)) {
        avio_closep(&fmt_ctx_->pb);
    }
    finished_.store(true, std::memory_order_release);
    AVF_INFO(TAG, "trailer written, mp4 complete: %s", url_.c_str());
}

void FfmpegMuxSink::fail(const std::string& msg) {
    if (failed_.exchange(true, std::memory_order_acq_rel)) return;
    {
        std::lock_guard<std::mutex> lk(error_mu_);
        error_ = msg;
    }
    AVF_ERROR(TAG, "mux failed: %s", msg.c_str());
}

}  // namespace ffmpeg
}  // namespace avf
