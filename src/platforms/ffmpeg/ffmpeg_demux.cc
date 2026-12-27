#include "avf/platforms/ffmpeg/ffmpeg_demux.h"

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

extern "C" {
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
}

#include "avf/core/allocator.h"
#include "avf/core/buffer.h"
#include "avf/core/caps.h"
#include "avf/core/error.h"
#include "avf/core/event.h"
#include "avf/core/logger.h"
#include "avf/core/memory.h"
#include "avf/core/message.h"
#include "avf/core/result.h"
#include "avf/core/structure.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)
#include "avf/platforms/android/types.h"
#endif

namespace avf {
const char* const TAG = "avf::ffmpeg::FfmpegDemux";

namespace ffmpeg {

namespace {

// ----- Logging helpers ------------------------------------------------------
#if defined(AVF_ANDROID_LOG_ENABLED)
#define DEMUX_LOGD(...) AVF_ALOGD(__VA_ARGS__)
#define DEMUX_LOGI(...) AVF_ALOGI(__VA_ARGS__)
#define DEMUX_LOGW(...) AVF_ALOGW(__VA_ARGS__)
#define DEMUX_LOGE(...) AVF_ALOGE(__VA_ARGS__)
#else
#define DEMUX_LOGD(...) ((void)0)
#define DEMUX_LOGI(...) ((void)0)
#define DEMUX_LOGW(...) ((void)0)
#define DEMUX_LOGE(...) ((void)0)
#endif

// ----- Custom AVIOContext callbacks for fd-based sources --------------------
// FFmpeg passes us an opaque void* per IO call. We squeeze the fd in there
// directly (intptr_t round-trip), so no per-instance heap state is needed.

int avio_read_cb(void* opaque, uint8_t* buf, int size) {
    const int fd = static_cast<int>(reinterpret_cast<intptr_t>(opaque));
    for (;;) {
        const ssize_t n = ::read(fd, buf, static_cast<size_t>(size));
        if (n > 0) {
            static std::atomic<int> s_trace{0};
            const int t = s_trace.fetch_add(1, std::memory_order_relaxed);
            if (t < 16) {
                const off_t after = ::lseek(fd, 0, SEEK_CUR);
                AVF_INFO("avf::ffmpeg::AVIO",
                         "read#%d fd=%d req=%d got=%zd new_pos=%lld",
                         t, fd, size, n, (long long)after);
            }
            return static_cast<int>(n);
        }
        if (n == 0) return AVERROR_EOF;
        if (errno == EINTR) continue;
        const int saved = errno;
        AVF_ERROR("avf::ffmpeg::AVIO", "read(fd=%d, %d) failed: %s",
                  fd, size, std::strerror(saved));
        return AVERROR(saved);
    }
}

void install_ffmpeg_log_bridge_once() {
    static std::once_flag flag;
    std::call_once(flag, []() {
        av_log_set_level(AV_LOG_DEBUG);
        av_log_set_callback([](void* /*avcl*/, int level,
                                const char* fmt, va_list vl) {
            // Drop ultra-verbose stuff.
            if (level > AV_LOG_DEBUG) return;
            char buf[1024];
            std::vsnprintf(buf, sizeof(buf), fmt, vl);
            // Strip trailing newline FFmpeg always appends.
            size_t n = std::strlen(buf);
            while (n > 0 && (buf[n-1] == '\n' || buf[n-1] == '\r'))
                buf[--n] = '\0';
            if (n == 0) return;
            avf::LogLevel al = avf::LogLevel::Debug;
            if      (level <= AV_LOG_ERROR)   al = avf::LogLevel::Error;
            else if (level <= AV_LOG_WARNING) al = avf::LogLevel::Warn;
            else if (level <= AV_LOG_INFO)    al = avf::LogLevel::Info;
            if (static_cast<int>(al) <
                static_cast<int>(avf::Logger::instance().level())) return;
            avf::Logger::instance().log(al, "ffmpeg", __FILE__, __LINE__,
                                        "av_log", std::string(buf, n));
        });
    });
}

int64_t avio_seek_cb(void* opaque, int64_t offset, int whence) {
    const int fd = static_cast<int>(reinterpret_cast<intptr_t>(opaque));
    // FFmpeg may OR AVSEEK_FORCE in; strip it before comparing.
    const int op = whence & ~AVSEEK_FORCE;
    if (op == AVSEEK_SIZE) {
        struct stat st{};
        if (::fstat(fd, &st) != 0) {
            const int saved = errno;
            AVF_ERROR("avf::ffmpeg::AVIO", "fstat(fd=%d) failed: %s",
                      fd, std::strerror(saved));
            return AVERROR(saved);
        }
        return static_cast<int64_t>(st.st_size);
    }
    const off_t r = ::lseek(fd, static_cast<off_t>(offset), op);
    if (r < 0) {
        const int saved = errno;
        AVF_ERROR("avf::ffmpeg::AVIO",
                  "lseek(fd=%d, off=%lld, whence=%d) failed: %s",
                  fd, static_cast<long long>(offset), op,
                  std::strerror(saved));
        return AVERROR(saved);
    }
    return static_cast<int64_t>(r);
}

// ----- Codec mapping --------------------------------------------------------
const char* video_codec_to_caps_name(AVCodecID id) noexcept {
    switch (id) {
        case AV_CODEC_ID_H264:        return "video/x-h264";
        case AV_CODEC_ID_HEVC:        return "video/x-h265";
        case AV_CODEC_ID_VP8:         return "video/x-vp8";
        case AV_CODEC_ID_VP9:         return "video/x-vp9";
        case AV_CODEC_ID_AV1:         return "video/x-av1";
        case AV_CODEC_ID_MPEG4:       return "video/x-mpeg4";
        case AV_CODEC_ID_MJPEG:       return "image/jpeg";
        default:                       return nullptr;
    }
}

const char* audio_codec_to_caps_name(AVCodecID id) noexcept {
    switch (id) {
        case AV_CODEC_ID_AAC:         return "audio/mpeg";
        case AV_CODEC_ID_MP3:         return "audio/mpeg";   // distinguished by mpegversion
        case AV_CODEC_ID_OPUS:        return "audio/x-opus";
        case AV_CODEC_ID_VORBIS:      return "audio/x-vorbis";
        case AV_CODEC_ID_FLAC:        return "audio/x-flac";
        // Uncompressed PCM (common in .mov/.wav). These carry already-decoded
        // samples, so there is no MediaCodec for them — the audio decoder runs
        // a raw passthrough that converts the source sample format to S16LE.
        case AV_CODEC_ID_PCM_S16LE:
        case AV_CODEC_ID_PCM_S16BE:
        case AV_CODEC_ID_PCM_S24LE:
        case AV_CODEC_ID_PCM_S24BE:
        case AV_CODEC_ID_PCM_S32LE:
        case AV_CODEC_ID_PCM_S32BE:
        case AV_CODEC_ID_PCM_F32LE:
        case AV_CODEC_ID_PCM_U8:      return "audio/x-raw";
        default:                       return nullptr;
    }
}

// For raw-PCM streams, the exact source sample layout the downstream decoder
// must convert from. nullptr for non-PCM codecs.
const char* pcm_codec_to_raw_format(AVCodecID id) noexcept {
    switch (id) {
        case AV_CODEC_ID_PCM_S16LE: return "S16LE";
        case AV_CODEC_ID_PCM_S16BE: return "S16BE";
        case AV_CODEC_ID_PCM_S24LE: return "S24LE";
        case AV_CODEC_ID_PCM_S24BE: return "S24BE";
        case AV_CODEC_ID_PCM_S32LE: return "S32LE";
        case AV_CODEC_ID_PCM_S32BE: return "S32BE";
        case AV_CODEC_ID_PCM_F32LE: return "F32LE";
        case AV_CODEC_ID_PCM_U8:    return "U8";
        default:                    return nullptr;
    }
}

// Pack arbitrary bytes into a Value (opaque string).
Value bytes_to_value(const uint8_t* data, size_t len) {
    return Value(std::string(reinterpret_cast<const char*>(data), len));
}

// Convert an FFmpeg packet's pts/dts (in stream time_base) into AVF ClockTime.
ClockTime to_clock_time(int64_t ts, AVRational time_base) noexcept {
    if (ts == AV_NOPTS_VALUE) return kClockTimeNone;
    // microseconds → nanoseconds.
    const int64_t us = av_rescale_q(ts, time_base, AVRational{1, 1'000'000});
    return ClockTime::from_microseconds(us);
}

// Build an AVF Buffer that owns a freshly-allocated heap copy of `data`.
BufferPtr make_buffer_from_bytes(const uint8_t* data, size_t size) {
    auto buffer = Buffer::create_allocated(size);
    if (!buffer || buffer->memory_count() == 0) return nullptr;
    MapInfo info{};
    const auto& mem = buffer->memory_at(0);
    if (!mem->map(MapMode::Write, &info) || !info.data) {
        return nullptr;
    }
    std::memcpy(info.data, data, size);
    mem->unmap(&info);
    return buffer;
}

// Returns "h264_mp4toannexb" / "hevc_mp4toannexb" if the stream needs Annex-B
// rewriting (i.e. extradata is in avcC/hvcC form), otherwise nullptr.
const char* annex_b_bsf_name(AVStream* stream) noexcept {
    if (!stream || !stream->codecpar) return nullptr;
    const auto codec_id = stream->codecpar->codec_id;
    const auto* extradata = stream->codecpar->extradata;
    const int   extradata_size = stream->codecpar->extradata_size;
    if (extradata == nullptr || extradata_size < 4) return nullptr;

    // Heuristic: avcC begins with 0x01, hvcC begins with 0x01 too. Annex-B
    // extradata begins with 0x00 0x00 0x00 0x01 (or 0x00 0x00 0x01).
    const bool looks_like_avcc =
        extradata[0] == 0x01 &&
        !(extradata[0] == 0x00 && extradata[1] == 0x00);

    if (!looks_like_avcc) return nullptr;
    if (codec_id == AV_CODEC_ID_H264) return "h264_mp4toannexb";
    if (codec_id == AV_CODEC_ID_HEVC) return "hevc_mp4toannexb";
    return nullptr;
}

}  // namespace

// ===========================================================================
// FfmpegDemux
// ===========================================================================

FfmpegDemux::FfmpegDemux(std::string name) : Element(std::move(name)) {}

FfmpegDemux::~FfmpegDemux() {
    if (task_) task_->stop();
    close_input();
}

// ----- State machine --------------------------------------------------------

StateChangeReturn FfmpegDemux::change_state_null_to_ready() {
    if (url_.empty() && fd_ < 0) {
        post_message(Message::make_error(
            this, Error(ErrorCode::InvalidArgument,
                        "FfmpegDemux: no source configured (set URL or fd)")));
        return StateChangeReturn::Failure;
    }
    return StateChangeReturn::Success;
}

StateChangeReturn FfmpegDemux::change_state_ready_to_paused() {
    if (!open_input()) {
        return StateChangeReturn::Failure;
    }
    create_src_pads_and_caps();

    return StateChangeReturn::Success;
}

void FfmpegDemux::start_initial_preroll() {
    // Idempotent: a stop() / paused_to_ready resets task_; subsequent calls
    // re-arm the pump. No-op once the task is already alive (either from a
    // prior preroll pump or from paused_to_playing).
    if (task_) return;
    wait_video_preroll_  = (video_pad_ != nullptr);
    wait_audio_preroll_  = (audio_pad_ != nullptr);
    preroll_video_count_ = 0;
    task_ = std::make_unique<Task>(name() + ":read", [this] { run_loop(); });
    task_->start();
}

StateChangeReturn FfmpegDemux::change_state_paused_to_playing() {
    // Two normal paths land here:
    //   1. After preview: start_initial_preroll() already created task_,
    //      which self-paused after forwarding kPrerollVideoPackets video
    //      packets. Resume to begin real playback.
    //   2. Defensive: caller skipped start_initial_preroll(). Spin the task
    //      up now so playback still works (just no preview frame).
    //
    // Disarm the preview self-pause BEFORE resume(). Without this, a
    // video-only pipeline (short PAUSED->PLAYING propagation chain) can
    // race: resume() fires while the read task is still Started (CAS
    // fails, no-op), then the task self-pauses with nobody to wake it.
    // The mutex serialises against run_loop's pause block, which re-checks
    // preview_play_armed_ under the same lock and skips pause if set.
    {
        std::lock_guard<std::mutex> lk(preroll_pause_mu_);
        preview_play_armed_ = true;
    }
    if (!task_) {
        task_ = std::make_unique<Task>(name() + ":read", [this] { run_loop(); });
        task_->start();
    } else {
        task_->resume();
    }
    return StateChangeReturn::Success;
}

StateChangeReturn FfmpegDemux::change_state_playing_to_paused() {
    // Re-arm preview self-pause for the next PAUSED-domain operation (e.g.
    // a seek-while-paused that wants a fresh preview frame after the seek).
    {
        std::lock_guard<std::mutex> lk(preroll_pause_mu_);
        preview_play_armed_ = false;
    }
    if (task_) task_->pause();
    return StateChangeReturn::Success;
}

StateChangeReturn FfmpegDemux::change_state_paused_to_ready() {
    if (task_) {
        task_->stop();
        task_.reset();
    }
    close_input();

    video_stream_index_  = -1;
    audio_stream_index_  = -1;
    eos_emitted_.store(false);
    seek_pending_.store(false);
    seek_preroll_pause_pending_.store(false);
    wait_video_preroll_  = false;
    wait_audio_preroll_  = false;
    {
        std::lock_guard<std::mutex> lk(preroll_pause_mu_);
        preview_play_armed_ = false;
    }
    current_segment_start_ns_ = 0;
    accumulated_base_ns_      = 0;
    last_emitted_pts_ns_.store(0);
    return StateChangeReturn::Success;
}

StateChangeReturn FfmpegDemux::change_state_ready_to_null() {
    return StateChangeReturn::Success;
}

// ----- Open / probe ---------------------------------------------------------

bool FfmpegDemux::open_input() {
    if (fmt_ctx_) return true;

    install_ffmpeg_log_bridge_once();

    int rc;
    const char* source_label = nullptr;
    std::string fd_label;

    if (fd_ >= 0) {
        {
            // Rewind FIRST so the head[] dump matches what FFmpeg will see.
            // PAUSED→READY→PAUSED cycles leave fd at the post-probe offset.
            if (::lseek(fd_, 0, SEEK_SET) == (off_t)-1) {
                AVF_ERROR(TAG, "fd=%d rewind failed: %s",
                          fd_, std::strerror(errno));
                return false;
            }
            struct stat st{};
            const int fr = ::fstat(fd_, &st);
            AVF_INFO(TAG, "fd=%d fstat=%d size=%lld mode=0%o",
                     fd_, fr, (long long)st.st_size, (unsigned)st.st_mode);
            unsigned char hdr[32]{};
            const ssize_t got = ::read(fd_, hdr, sizeof(hdr));
            char hex[3 * sizeof(hdr) + 1]{};
            for (ssize_t i = 0; i < got; ++i) {
                std::snprintf(hex + i * 3, 4, "%02x ", hdr[i]);
            }
            AVF_INFO(TAG, "fd=%d head[%zd]: %s", fd_, got, hex);
            // Rewind again now that we've peeked.
            ::lseek(fd_, 0, SEEK_SET);
        }

        // ---- Custom AVIOContext over caller-owned fd -------------------
        constexpr int kAvioBufSize = 32 * 1024;
        avio_buf_ = static_cast<unsigned char*>(av_malloc(kAvioBufSize));
        if (!avio_buf_) {
            AVF_ERROR(TAG, "av_malloc(avio_buf) failed");
            return false;
        }
        avio_ctx_ = avio_alloc_context(
            avio_buf_, kAvioBufSize,
            /*write_flag=*/0,
            reinterpret_cast<void*>(static_cast<intptr_t>(fd_)),
            &avio_read_cb, /*write_packet=*/nullptr, &avio_seek_cb);
        if (!avio_ctx_) {
            av_freep(&avio_buf_);
            AVF_ERROR(TAG, "avio_alloc_context failed");
            return false;
        }

        fmt_ctx_ = avformat_alloc_context();
        if (!fmt_ctx_) {
            av_freep(&avio_ctx_->buffer);
            avio_context_free(&avio_ctx_);
            AVF_ERROR(TAG, "avformat_alloc_context failed");
            return false;
        }
        fmt_ctx_->pb     = avio_ctx_;
        fmt_ctx_->flags |= AVFMT_FLAG_CUSTOM_IO;

        // url = nullptr → libavformat skips its protocol layer and uses
        // fmt_ctx_->pb directly. Probing reads from us via avio_read_cb.
        rc = avformat_open_input(&fmt_ctx_, nullptr, nullptr, nullptr);

        fd_label     = "fd:" + std::to_string(fd_);
        source_label = fd_label.c_str();
    } else {
        rc = avformat_open_input(&fmt_ctx_, url_.c_str(), nullptr, nullptr);
        source_label = url_.c_str();
    }

    if (rc < 0) {
        char errbuf[AV_ERROR_MAX_STRING_SIZE]{};
        av_strerror(rc, errbuf, sizeof(errbuf));
        AVF_ERROR(TAG, "avformat_open_input(%s) failed: %s", source_label, errbuf);
        post_message(Message::make_error(
            this, Error(ErrorCode::IoFailed,
                        std::string("avformat_open_input: ") + errbuf)));
        return false;
    }

    rc = avformat_find_stream_info(fmt_ctx_, nullptr);
    if (rc < 0) {
        AVF_ERROR(TAG, "avformat_find_stream_info failed (%d)", rc);
        close_input();
        post_message(Message::make_error(
            this, Error(ErrorCode::IoFailed, "avformat_find_stream_info failed")));
        return false;
    }

    // Pick the first H.264/H.265/VP9/AV1 video and first AAC/Opus/MP3 audio.
    for (unsigned i = 0; i < fmt_ctx_->nb_streams; ++i) {
        AVStream* s = fmt_ctx_->streams[i];
        switch (s->codecpar->codec_type) {
            case AVMEDIA_TYPE_VIDEO:
                if (video_stream_index_ < 0 &&
                    video_codec_to_caps_name(s->codecpar->codec_id)) {
                    video_stream_index_ = static_cast<int>(i);
                }
                break;
            case AVMEDIA_TYPE_AUDIO:
                if (audio_stream_index_ < 0 &&
                    audio_codec_to_caps_name(s->codecpar->codec_id)) {
                    audio_stream_index_ = static_cast<int>(i);
                }
                break;
            default:
                break;
        }
    }

    if (video_stream_index_ < 0 && audio_stream_index_ < 0) {
        AVF_ERROR(TAG, "no supported streams in %s", source_label);
        close_input();
        post_message(Message::make_error(
            this, Error(ErrorCode::NotSupported, "no supported streams")));
        return false;
    }

    AVF_INFO(TAG, "opened '%s': v=%d a=%d duration=%lld us",
             source_label, video_stream_index_, audio_stream_index_,
             static_cast<long long>(fmt_ctx_->duration));
    return true;
}

void FfmpegDemux::close_input() {
    if (video_bsf_) {
        av_bsf_free(&video_bsf_);
        video_bsf_ = nullptr;
    }
    if (fmt_ctx_) {
        avformat_close_input(&fmt_ctx_);
        fmt_ctx_ = nullptr;
    }
    if (avio_ctx_) {
        av_freep(&avio_ctx_->buffer);
        avio_context_free(&avio_ctx_);
        avio_ctx_ = nullptr;
        avio_buf_ = nullptr;
    } else if (avio_buf_) {
        av_freep(&avio_buf_);
    }
    // fd_ ownership stays with the caller — do not close it.
}

// ----- Pads & Caps publication ---------------------------------------------

void FfmpegDemux::create_src_pads_and_caps() {
    auto build_video_caps = [](AVStream* s) -> CapsPtr {
        const auto* caps_name = video_codec_to_caps_name(s->codecpar->codec_id);
        if (!caps_name) return nullptr;

        Structure st(caps_name);
        st.set("width",  Value(static_cast<int64_t>(s->codecpar->width)));
        st.set("height", Value(static_cast<int64_t>(s->codecpar->height)));

        if (s->avg_frame_rate.num > 0 && s->avg_frame_rate.den > 0) {
            st.set("framerate",
                   Value(Fraction{s->avg_frame_rate.num, s->avg_frame_rate.den}));
        }

        const bool needs_annexb = annex_b_bsf_name(s) != nullptr;
        if (s->codecpar->codec_id == AV_CODEC_ID_H264 ||
            s->codecpar->codec_id == AV_CODEC_ID_HEVC) {
            st.set("stream-format",
                   Value(std::string(needs_annexb ? "byte-stream" : "avc")));
            st.set("alignment", Value(std::string("au")));
        }

        // Always publish the original codec_data; decoders that prefer it over
        // inline SPS/PPS (e.g. MediaCodec configured in "avc" mode) can pick
        // it up here.
        if (s->codecpar->extradata && s->codecpar->extradata_size > 0) {
            st.set("codec_data",
                   bytes_to_value(s->codecpar->extradata,
                                  static_cast<size_t>(s->codecpar->extradata_size)));
        }
        return Caps::from_structure(std::move(st));
    };

    auto build_audio_caps = [](AVStream* s) -> CapsPtr {
        const auto* caps_name = audio_codec_to_caps_name(s->codecpar->codec_id);
        if (!caps_name) return nullptr;

        Structure st(caps_name);
        st.set("rate",     Value(static_cast<int64_t>(s->codecpar->sample_rate)));
        st.set("channels", Value(static_cast<int64_t>(s->codecpar->ch_layout.nb_channels)));

        if (s->codecpar->codec_id == AV_CODEC_ID_AAC) {
            st.set("mpegversion", Value(static_cast<int64_t>(4)));
            st.set("stream-format", Value(std::string("raw")));
        } else if (s->codecpar->codec_id == AV_CODEC_ID_MP3) {
            st.set("mpegversion", Value(static_cast<int64_t>(1)));
        } else if (const char* pf = pcm_codec_to_raw_format(s->codecpar->codec_id)) {
            st.set("format", Value(std::string(pf)));
        }

        if (s->codecpar->extradata && s->codecpar->extradata_size > 0) {
            st.set("codec_data",
                   bytes_to_value(s->codecpar->extradata,
                                  static_cast<size_t>(s->codecpar->extradata_size)));
        }
        return Caps::from_structure(std::move(st));
    };

    if (video_stream_index_ >= 0) {
        AVStream* s = fmt_ctx_->streams[video_stream_index_];
        if (annex_b_bsf_name(s)) {
            if (!init_bitstream_filter(s, &video_bsf_)) {
                AVF_WARN(TAG, "failed to set up Annex-B bsf for video — passing through");
            }
        }
        if (!video_pad_) {
            video_pad_ = add_pad("video_0", PadDirection::Src);
            video_pad_->set_event_fn(&FfmpegDemux::on_src_event);
        }

        if (auto caps = build_video_caps(s)) {
            video_pad_->set_current_caps(caps);
            video_pad_->send_event(Event::make_caps(caps));
        }
        emit_segment_on_pad(video_pad_, 0, 0, /*seqnum=*/0);
    }

    if (audio_stream_index_ >= 0) {
        AVStream* s = fmt_ctx_->streams[audio_stream_index_];
        if (!audio_pad_) {
            audio_pad_  = add_pad("audio_0", PadDirection::Src);
            audio_pad_->set_event_fn(&FfmpegDemux::on_src_event);
        }

        if (auto caps = build_audio_caps(s)) {
            audio_pad_->set_current_caps(caps);
            audio_pad_->send_event(Event::make_caps(caps));
        }
        emit_segment_on_pad(audio_pad_, 0, 0, /*seqnum=*/0);
    }

    current_segment_start_ns_ = 0;
    accumulated_base_ns_      = 0;
    last_emitted_pts_ns_.store(0, std::memory_order_release);
}

void FfmpegDemux::emit_segment_on_pad(Pad* pad, int64_t start_ns,
                                      int64_t base_ns, uint32_t seqnum) const {
    if (!pad) return;
    Segment seg;
    seg.rate     = 1.0;
    seg.start    = ClockTime(start_ns);
    seg.position = ClockTime(start_ns);
    seg.base     = ClockTime(base_ns);
    seg.stop     = (fmt_ctx_ && fmt_ctx_->duration > 0)
                       ? ClockTime::from_microseconds(fmt_ctx_->duration)
                       : kClockTimeInfinity;
    auto ev = Event::make_segment(seg);
    ev->set_seqnum(seqnum);
    pad->send_event(std::move(ev));
}

// ----- Bit-stream filter ----------------------------------------------------

bool FfmpegDemux::init_bitstream_filter(AVStream* stream, AVBSFContext** out_bsf) {
    const char* name = annex_b_bsf_name(stream);
    if (!name) return true;  // nothing to do

    const AVBitStreamFilter* bsf = av_bsf_get_by_name(name);
    if (!bsf) {
        AVF_ERROR(TAG, "bsf '%s' not found", name);
        return false;
    }
    AVBSFContext* ctx = nullptr;
    int rc = av_bsf_alloc(bsf, &ctx);
    if (rc < 0 || !ctx) {
        AVF_ERROR(TAG, "av_bsf_alloc(%s) failed: %d", name, rc);
        return false;
    }
    rc = avcodec_parameters_copy(ctx->par_in, stream->codecpar);
    if (rc < 0) {
        AVF_ERROR(TAG, "avcodec_parameters_copy failed: %d", rc);
        av_bsf_free(&ctx);
        return false;
    }
    ctx->time_base_in = stream->time_base;
    rc = av_bsf_init(ctx);
    if (rc < 0) {
        AVF_ERROR(TAG, "av_bsf_init failed: %d", rc);
        av_bsf_free(&ctx);
        return false;
    }
    *out_bsf = ctx;
    AVF_INFO(TAG, "installed bsf '%s' on stream %d", name, stream->index);
    return true;
}

// ----- Read loop ------------------------------------------------------------

void FfmpegDemux::run_loop() {
    if (!fmt_ctx_) {
        return;
    }

    if (seek_pending_.exchange(false, std::memory_order_acq_rel)) {
        const int64_t  target_us = seek_target_us_.load();
        const uint32_t seqnum    = seek_seqnum_.load(std::memory_order_acquire);
        const int64_t  target_ns = target_us * 1000;
        // Seek anchored on the video stream (falling back to audio, then the
        // container default). Seeking with stream=-1 positions by the format's
        // generic/file-offset mechanism, which can leave the read head PAST the
        // previous video keyframe: the decoder's first decodable frame then
        // lands on the NEXT keyframe (after the target), which VideoTrackSource
        // rejects as a "distant first frame" — the preview appears frozen until
        // it recovers. Anchoring BACKWARD on the video stream's own keyframe
        // index guarantees we land on a keyframe <= target so forward decode
        // can reach it.
        int     seek_stream = video_stream_index_ >= 0 ? video_stream_index_
                                                       : audio_stream_index_;
        int64_t seek_ts;
        if (seek_stream >= 0) {
            seek_ts = av_rescale_q(target_us, AVRational{1, 1'000'000},
                                   fmt_ctx_->streams[seek_stream]->time_base);
        } else {
            seek_stream = -1;
            seek_ts = av_rescale_q(target_us, AVRational{1, 1'000'000},
                                   AV_TIME_BASE_Q);
        }
        const int rc =
            av_seek_frame(fmt_ctx_, seek_stream, seek_ts, AVSEEK_FLAG_BACKWARD);
        const bool seek_ok = (rc >= 0);
        // FLUSH_START was already emitted by handle_seek() on the seeking
        // thread (to unblock a read task parked in a downstream queue push).
        // Here we always emit the matching FLUSH_STOP — even on failure — so
        // the flushing flag downstream is cleared and playback can resume;
        // otherwise a failed seek would leave the queues dropping forever.
        auto stamped = [seqnum](EventPtr e) -> EventPtr {
            if (e) e->set_seqnum(seqnum);
            return e;
        };
        if (!seek_ok) {
            AVF_WARN(TAG, "av_seek_frame(%lld us) failed: %d",
                       static_cast<long long>(target_us), rc);
            if (video_pad_) {
                video_pad_->send_event(stamped(Event::make_flush_stop(true)));
            }
            if (audio_pad_) {
                audio_pad_->send_event(stamped(Event::make_flush_stop(true)));
            }
        } else {
            AVF_INFO(TAG, "seeked to %lld us (seq=%u, anchor_stream=%d)",
                       static_cast<long long>(target_us), seqnum, seek_stream);
            // Commit the seek BEFORE FLUSH_STOP so wait_seek_applied() can
            // confirm it without depending on the flush event's pad traversal.
            applied_seqnum_.store(seqnum, std::memory_order_release);
            applied_cv_.notify_all();
            const int64_t last_pts = last_emitted_pts_ns_.load(
                std::memory_order_acquire);
            const int64_t consumed =
                last_pts > current_segment_start_ns_
                    ? last_pts - current_segment_start_ns_
                    : 0;
            accumulated_base_ns_     += consumed;
            current_segment_start_ns_ = target_ns;
            last_emitted_pts_ns_.store(target_ns, std::memory_order_release);

            if (video_pad_) {
                video_pad_->send_event(stamped(Event::make_flush_stop(true)));
                emit_segment_on_pad(video_pad_, target_ns, accumulated_base_ns_,
                                    seqnum);
            }
            if (audio_pad_) {
                audio_pad_->send_event(stamped(Event::make_flush_stop(true)));
                emit_segment_on_pad(audio_pad_, target_ns, accumulated_base_ns_,
                                    seqnum);
            }
            eos_emitted_.store(false);
        }
        if (video_bsf_) av_bsf_flush(video_bsf_);

        if (seek_preroll_pause_pending_.exchange(false)) {
            if (seek_ok) {
                wait_video_preroll_  = (video_pad_ != nullptr);
                wait_audio_preroll_  = (audio_pad_ != nullptr);
                preroll_video_count_ = 0;
            } else if (task_) {
                task_->pause();
            }
        }

        // seqnum == 0 marks an internal seek (loop-on-EOF). User code never
        // observes it: no SeekDone callback, no UI churn.
        if (seqnum != 0) {
            post_message(Message::make_seek_done(this, seek_ok,
                                                 ClockTime(target_ns), seqnum));
        }
    }

    AVPacket* pkt = av_packet_alloc();
    if (!pkt) return;

    const int rc = av_read_frame(fmt_ctx_, pkt);
    if (rc < 0) {
        av_packet_free(&pkt);
        if (rc == AVERROR_EOF) {
            if (!eos_emitted_.exchange(true)) {
                AVF_INFO(TAG, "EOF reached, pushed v=%lld a=%lld packets",
                         (long long)diag_video_pushed_.load(),
                         (long long)diag_audio_pushed_.load());
                if (video_bsf_) {
                    av_bsf_send_packet(video_bsf_, nullptr);
                    AVPacket* drain = av_packet_alloc();
                    while (drain && av_bsf_receive_packet(video_bsf_, drain) == 0) {
                        forward_packet(drain, video_stream_index_);
                        av_packet_unref(drain);
                    }
                    av_packet_free(&drain);
                }
                if (video_pad_) video_pad_->send_event(Event::make_eos());
                if (audio_pad_) audio_pad_->send_event(Event::make_eos());
            }
        }
        // Park the read task on EOF ONLY if no seek is in flight. Serialise
        // with handle_seek()'s resume (park_mu_): if a seek arrives as we hit
        // EOF, we must NOT park - run_loop() returns while the task stays
        // Started, and Task::run() re-invokes run_loop() to apply the seek and
        // emit its FLUSH_STOP (see park_mu_ in the header).
        {
            std::lock_guard<std::mutex> lk(park_mu_);
            if (task_ && !seek_pending_.load(std::memory_order_acquire)) {
                task_->pause();
            }
        }
        return;
    }

    const int  stream_index = pkt->stream_index;
    if (stream_index == video_stream_index_ && video_bsf_) {
        // Run packet through bsf — may yield 0..N filtered packets.
        int send_rc = av_bsf_send_packet(video_bsf_, pkt);
        if (send_rc < 0) {
            av_packet_free(&pkt);
            return;
        }
        AVPacket* out = av_packet_alloc();
        while (out && av_bsf_receive_packet(video_bsf_, out) == 0) {
            forward_packet(out, stream_index);
            av_packet_unref(out);
        }
        av_packet_free(&out);
    } else {
        forward_packet(pkt, stream_index);
    }
    av_packet_free(&pkt);

    // Preview self-pause.
    //
    // The contract with the caller: forward exactly enough packets per stream
    // for downstream sinks to surface their preroll buffer, then stop the
    // read task so we don't keep filling MediaCodec's output pool while the
    // pipeline sits in PAUSED. The pool is shallow (~9 GraphicBuffers); if we
    // overrun it, vdec.finish_frame() blocks inside q-v-render.push() on the
    // MediaCodec ALooper thread, which then deadlocks the first
    // releaseOutputBufferAtTime() call from vsink at play() time (same
    // ALooper). See the "TRIED AND REVERTED" comment in android_video_sink.cc.
    //
    // Pause rule:
    //   * Has video: keep going until kPrerollVideoPackets video packets have
    //     been forwarded. A single IDR is NOT enough — hardware H.264 decoders
    //     need ~3-5 packets to fill their internal pipeline before emitting
    //     the first decoded frame. 8 leaves comfortable headroom for the
    //     decoder while staying well under the codec output pool
    //     (~9 GraphicBuffers) so vsink can never deadlock at play() time
    //     (subsequent frames in PAUSED are dropped back to the codec by
    //     AndroidVideoSink::preroll, see comment there).
    //   * Audio-only fallback: forward one audio packet and stop. AAC decoders
    //     surface a frame from the first AU.
    //
    // Packets that haven't been forwarded by the time we pause are NOT lost:
    // av_read_frame's cursor sits where it left off, and
    // change_state_paused_to_playing() resumes the task at play().
    constexpr int64_t kPrerollVideoPackets = 8;
    if (wait_video_preroll_ || wait_audio_preroll_) {
        const bool has_video = (video_pad_ != nullptr);
        if (has_video) {
            if (stream_index == video_stream_index_) ++preroll_video_count_;
            if (preroll_video_count_ >= kPrerollVideoPackets) {
                wait_video_preroll_ = false;
                wait_audio_preroll_ = false;  // video gates preview preroll
            }
        } else {
            if (stream_index == audio_stream_index_) {
                wait_audio_preroll_ = false;
            }
        }
        if (!wait_video_preroll_ && !wait_audio_preroll_ && task_ &&
            !seek_pending_.load(std::memory_order_acquire)) {
            // Serialise with change_state_paused_to_playing(): if PLAYING has
            // already been requested, skip the self-pause — the resume() over
            // there may have already fired as a no-op (we were still Started)
            // and there's no second resumer. The mutex closes the race even if
            // the two threads collide here.
            std::lock_guard<std::mutex> lk(preroll_pause_mu_);
            if (!preview_play_armed_) {
                task_->pause();
            }
        }
    }
}

// ----- Packet → Buffer push -------------------------------------------------

FlowReturn FfmpegDemux::forward_packet(AVPacket* pkt, int stream_index) {
    Pad* pad = nullptr;
    AVStream* stream = nullptr;

    if (stream_index == video_stream_index_) {
        pad    = video_pad_;
        stream = fmt_ctx_->streams[video_stream_index_];
    } else if (stream_index == audio_stream_index_) {
        pad    = audio_pad_;
        stream = fmt_ctx_->streams[audio_stream_index_];
    }
    if (!pad || !stream) return FlowReturn::NotLinked;

    // Pad intentionally not consumed (e.g. VideoTrackSource links only video, leaving
    // the audio pad dangling): drop the packet WITHOUT building a buffer or
    // pushing. Otherwise every audio packet would round-trip to a peerless pad,
    // return NotLinked, and spam the log — pure wasted work during every seek.
    if (!pad->is_linked()) return FlowReturn::Ok;

    auto buffer = make_buffer_from_bytes(pkt->data, static_cast<size_t>(pkt->size));
    if (!buffer) return FlowReturn::Error;

    buffer->pts      = to_clock_time(pkt->pts, stream->time_base);
    buffer->dts      = to_clock_time(pkt->dts, stream->time_base);
    if (pkt->duration > 0) {
        buffer->duration = to_clock_time(pkt->duration, stream->time_base);
    }

    uint32_t flags = 0;
    if (pkt->flags & AV_PKT_FLAG_KEY)        flags |= static_cast<uint32_t>(BufferFlag::KeyUnit);
    if (pkt->flags & AV_PKT_FLAG_CORRUPT)    flags |= static_cast<uint32_t>(BufferFlag::Corrupted);
    if (pkt->flags & AV_PKT_FLAG_DISPOSABLE) flags |= static_cast<uint32_t>(BufferFlag::DroppedHint);
    if ((pkt->flags & AV_PKT_FLAG_KEY) == 0) flags |= static_cast<uint32_t>(BufferFlag::Delta);
    buffer->flags = flags;

    if (buffer->pts.is_valid()) {
        const int64_t pts_ns = buffer->pts.nanoseconds();
        int64_t prev = last_emitted_pts_ns_.load(std::memory_order_relaxed);
        while (pts_ns > prev &&
               !last_emitted_pts_ns_.compare_exchange_weak(
                   prev, pts_ns, std::memory_order_acq_rel)) {
            // CAS loop: another thread (forwarding the other stream) may have
            // bumped it concurrently; we keep trying as long as our pts wins.
        }
    }

    const auto ret = pad->push(buffer);
    if (ret == FlowReturn::Ok) {
        if (stream_index == video_stream_index_) {
            diag_video_pushed_.fetch_add(1, std::memory_order_relaxed);
        } else if (stream_index == audio_stream_index_) {
            diag_audio_pushed_.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (ret == FlowReturn::Flushing) {
        // Expected during a seek's flush window: handle_seek() flips the queues
        // to flushing on the caller thread, and the downstream FLUSH_START can
        // take ~10-15ms (synchronous AMediaCodec_flush in vdec). Until this
        // free-running read task picks up seek_pending_ and repositions, it
        // keeps forwarding pre-seek packets that the flushing queue correctly
        // rejects. These are stale and meant to be dropped — throttle the warn
        // so one seek doesn't emit dozens of identical lines.
        const uint64_t n =
            diag_flush_drop_.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n == 1 || (n % 500) == 0) {
            AVF_WARN(TAG,
                     "push to %s returned Flushing (pre-seek drop, lifetime=%llu)",
                     stream_index == video_stream_index_ ? "video" : "audio",
                     (unsigned long long)n);
        }
    } else {
        AVF_WARN(TAG, "push to %s returned %d",
                 stream_index == video_stream_index_ ? "video" : "audio",
                 static_cast<int>(ret));
    }
    return ret;
}

// ----- Upstream Seek event --------------------------------------------------

bool FfmpegDemux::on_src_event(Pad* pad, EventPtr event) {
    if (!pad || !event) return false;
    auto* self = static_cast<FfmpegDemux*>(pad->owner());
    if (!self) return false;

    switch (event->type()) {
        case EventType::Seek: {
            const auto target = event->segment().position;
            if (!target.is_valid()) return false;
            return self->handle_seek(target.nanoseconds(), event->seqnum());
        }
        default:
            return false;
    }
}

bool FfmpegDemux::handle_seek(int64_t pos_ns, uint32_t seqnum) {
    seek_target_us_.store(pos_ns / 1000);
    seek_seqnum_.store(seqnum, std::memory_order_release);
    if (current_state() == State::Paused) {
        seek_preroll_pause_pending_.store(true, std::memory_order_release);
    }
    // Flushing seek, GStreamer-style. FLUSH_START is a non-serialized event
    // handled synchronously downstream: it sets each queue's flushing flag and
    // wakes not_full_cv_, so a read task blocked inside a queue's blocking
    // push() (the PLAYING->PAUSED case, where q-v-pre fills and the reader
    // parks in push() — task_->resume() alone can never wake it) returns
    // Flushing and loops back to run_loop(), which performs av_seek_frame() and
    // emits the matching FLUSH_STOP + SEGMENT.
    //
    // ORDERING IS LOAD-BEARING: emit FLUSH_START *before* publishing
    // seek_pending_, and pair this release store with the acquire exchange in
    // run_loop(). This guarantees FLUSH_START happens-before the FLUSH_STOP
    // that run_loop() emits once it observes seek_pending_. The previous order
    // (publish, then FLUSH_START) let a freely-running read task (a during-
    // playback seek, queues not full) consume seek_pending_ and emit FLUSH_STOP
    // *before* this thread sent FLUSH_START — orphaning FLUSH_START so the
    // queues stayed flushing forever, dropping every post-seek packet (the
    // "push to audio returned 2" storm followed by audio underrun). With
    // FLUSH_START first, the worst case is the reader spinning briefly,
    // reading+dropping a bounded handful of packets (pushes return Flushing
    // immediately, so it never re-blocks) until it observes seek_pending_, then
    // it picks up the seek and clears the flush — self-healing, no sustained
    // underrun.
    auto stamped = [seqnum](EventPtr e) -> EventPtr {
        if (e) e->set_seqnum(seqnum);
        return e;
    };
    if (video_pad_) video_pad_->send_event(stamped(Event::make_flush_start()));
    if (audio_pad_) audio_pad_->send_event(stamped(Event::make_flush_start()));

    // Publish AFTER FLUSH_START (release); paired with the acquire exchange in
    // run_loop() so the matching FLUSH_STOP can never precede FLUSH_START.
    seek_pending_.store(true, std::memory_order_release);

    // Serialise with run_loop()'s park-on-EOF (park_mu_): if the read task is
    // about to park on EOF, resume() must not be a lost no-op - the park side
    // re-checks seek_pending_ under the same lock and skips parking, so this
    // seek is guaranteed to be applied.
    {
        std::lock_guard<std::mutex> lk(park_mu_);
        if (task_) task_->resume();
    }
    return true;
}

bool FfmpegDemux::seek(ClockTime position, uint32_t seqnum) {
    if (!position.is_valid()) return false;
    return handle_seek(position.nanoseconds(), seqnum);
}

bool FfmpegDemux::wait_seek_applied(uint32_t seqnum, int timeout_ms) {
    std::unique_lock<std::mutex> lk(applied_mu_);
    if (timeout_ms <= 0) {
        applied_cv_.wait(lk, [&] {
            return applied_seqnum_.load(std::memory_order_acquire) >= seqnum;
        });
        return true;
    }
    return applied_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] {
        return applied_seqnum_.load(std::memory_order_acquire) >= seqnum;
    });
}

ClockTime FfmpegDemux::duration() const noexcept {
    if (!fmt_ctx_ || fmt_ctx_->duration == AV_NOPTS_VALUE ||
        fmt_ctx_->duration <= 0) {
        return kClockTimeNone;
    }
    return ClockTime::from_microseconds(fmt_ctx_->duration);
}

ClockTime FfmpegDemux::floor_keyframe(ClockTime target) const noexcept {
    if (!fmt_ctx_ || video_stream_index_ < 0) return kClockTimeNone;
    AVStream* s = fmt_ctx_->streams[video_stream_index_];
    if (!s) return kClockTimeNone;
    // Public index API (lavf 59+/ffmpeg 5.0): no direct index_entries access.
    if (avformat_index_get_entries_count(s) <= 0) return kClockTimeNone;

    const int64_t want_ts =
        av_rescale_q(target.is_valid() ? target.nanoseconds() : 0,
                     AVRational{1, 1'000'000'000}, s->time_base);
    int idx = av_index_search_timestamp(s, want_ts, AVSEEK_FLAG_BACKWARD);
    if (idx < 0) idx = 0;  // target before the first index entry -> first keyframe
    const AVIndexEntry* e = avformat_index_get_entry(s, idx);
    if (!e || e->timestamp == AV_NOPTS_VALUE) return kClockTimeNone;

    const int64_t kf_ns =
        av_rescale_q(e->timestamp, s->time_base, AVRational{1, 1'000'000'000});
    return ClockTime(kf_ns);
}

int64_t FfmpegDemux::video_frame_duration_ns() const noexcept {
    if (!fmt_ctx_ || video_stream_index_ < 0) return 0;
    AVStream* s = fmt_ctx_->streams[video_stream_index_];
    if (!s) return 0;
    AVRational fr = s->avg_frame_rate;
    if (fr.num <= 0 || fr.den <= 0) fr = s->r_frame_rate;
    if (fr.num <= 0 || fr.den <= 0) return 0;
    // Frame period = den/num seconds -> ns.
    return av_rescale_q(1, AVRational{fr.den, fr.num}, AVRational{1, 1'000'000'000});
}

}  // namespace ffmpeg
}  // namespace avf
