// FfmpegMuxSink — mp4 muxer backed by libavformat (ADR-0009).
//
// The terminal element of the export pipeline. It exposes one sink pad per
// enabled stream:
//
//   - video_sink_pad(): linked from a video encoder's src pad. Accepts
//     byte-stream (Annex-B) H.264 / H.265 packets — the first one carries
//     CODEC_CONFIG (BufferFlag::HeaderConfig) with Annex-B SPS/PPS (and VPS
//     for HEVC). The mux turns that csd into an avcC / hvcC extradata box;
//     subsequent packets are rewritten Annex-B → 4-byte length-prefixed AVCC
//     before av_interleaved_write_frame.
//
//   - audio_sink_pad(): linked from an AAC encoder's src pad. Accepts raw
//     mp4-style AAC access units (no ADTS) — the first one is HeaderConfig and
//     carries the AudioSpecificConfig (csd-0) verbatim, used as extradata.
//
// Multi-producer / single-writer (ADR-0009 sequencing): each chain_fn runs on
// the producing encoder's output task and only touches the per-stream queue;
// a dedicated mux writer thread serialises every libavformat call (header /
// av_interleaved_write_frame / trailer) and interleaves packets in PTS order.
// Direct concurrent writes into AVFormatContext are forbidden.
//
// Bounded lead window (ADR-0009): a producer back-pressures when its head
// PTS is more than `lead_window_us_` ahead of the OTHER stream's last-written
// PTS, AND when its per-stream queue exceeds `max_queue_packets_`. This caps
// memory and keeps the on-disk interleave tight.
//
// EOS policy: the writer waits until every ENABLED stream has delivered EOS
// (and drained its queue) before calling av_write_trailer. Video-only export
// is supported by simply never calling set_audio_format(); A/V export waits
// for both.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "avf/core/element.h"
#include "avf/core/pad.h"
#include "avf/core/result.h"

struct AVFormatContext;
struct AVStream;

namespace avf {
namespace ffmpeg {

class FfmpegMuxSink final : public Element {
public:
    explicit FfmpegMuxSink(std::string name);
    ~FfmpegMuxSink() override;

    // Configure before linking / first buffer. The output is an mp4 file path.
    void set_output_url(std::string url) { url_ = std::move(url); }

    // Enable + describe the video stream. mime is "video/avc" (H.264) or
    // "video/hevc" (H.265); w/h/fps mirror the encoder's VideoEncoderConfig.
    void set_video_format(std::string mime, int width, int height, int fps);

    // Enable + describe the audio stream. mime is "audio/mp4a-latm" (AAC).
    void set_audio_format(std::string mime, int sample_rate, int channels);

    // Pads — only the ones whose stream has been enabled return a non-null
    // pointer.
    [[nodiscard]] Pad* video_sink_pad() const noexcept { return video_pad_; }
    [[nodiscard]] Pad* audio_sink_pad() const noexcept { return audio_pad_; }

    // True once the trailer has been written and the file is complete.
    [[nodiscard]] bool finished() const noexcept { return finished_.load(std::memory_order_acquire); }
    // True if any muxing step failed; the file is then incomplete/invalid.
    [[nodiscard]] bool failed()   const noexcept { return failed_.load(std::memory_order_acquire); }
    [[nodiscard]] std::string     error_message() const;

protected:
    // Spin up / down the writer thread.
    StateChangeReturn change_state_paused_to_playing() override;
    StateChangeReturn change_state_playing_to_paused() override;
    StateChangeReturn change_state_paused_to_ready()   override;

private:
    enum class StreamKind : uint8_t { Video = 0, Audio = 1 };

    struct QueuedPacket {
        int64_t  pts_us  = 0;
        int64_t  dts_us  = 0;
        bool     keyframe = false;
        std::vector<uint8_t> data;   // AVCC-framed (video) or raw AU (audio)
    };

    struct StreamCtx {
        bool        enabled = false;
        StreamKind  kind    = StreamKind::Video;
        std::string mime;
        // video:
        int         width  = 0;
        int         height = 0;
        int         fps    = 30;
        // audio:
        int         sample_rate = 0;
        int         channels    = 0;

        AVStream*   av_stream    = nullptr;
        int         stream_index = -1;
        std::vector<uint8_t> extradata;  // built lazily from CODEC_CONFIG

        std::deque<QueuedPacket> queue;
        int64_t  last_queued_pts_us  = INT64_MIN;
        int64_t  last_written_pts_us = INT64_MIN;
        bool     eos_received        = false;  // EOS event arrived
        bool     drained             = false;  // queue empty after EOS
    };

    // chain / event callbacks, dispatched per pad with its StreamKind closed in.
    static FlowReturn on_chain_video(Pad* pad, BufferPtr buffer);
    static FlowReturn on_chain_audio(Pad* pad, BufferPtr buffer);
    static bool       on_event_video(Pad* pad, EventPtr event);
    static bool       on_event_audio(Pad* pad, EventPtr event);

    FlowReturn handle_buffer(StreamKind kind, const BufferPtr& buffer);
    FlowReturn handle_codec_config_locked(StreamKind kind, const BufferPtr& buffer);
    FlowReturn enqueue_packet(StreamKind kind, QueuedPacket pkt);
    void       mark_eos(StreamKind kind);

    bool ensure_open_locked();         // returns true once header_written_
    bool open_output_locked();         // alloc fmt_ctx, write header
    void writer_loop_();
    void finalize_locked();            // av_write_trailer + close avio
    void fail(const std::string& msg);

    StreamCtx&       ctx(StreamKind k)       noexcept { return k == StreamKind::Video ? video_ : audio_; }
    const StreamCtx& ctx(StreamKind k) const noexcept { return k == StreamKind::Video ? video_ : audio_; }
    StreamCtx&       other(StreamKind k)       noexcept { return k == StreamKind::Video ? audio_ : video_; }
    const StreamCtx& other(StreamKind k) const noexcept { return k == StreamKind::Video ? audio_ : video_; }

    std::string url_;

    StreamCtx video_;
    StreamCtx audio_;

    Pad* video_pad_ = nullptr;
    Pad* audio_pad_ = nullptr;

    AVFormatContext* fmt_ctx_         = nullptr;
    bool             header_written_  = false;
    std::atomic<bool> finished_{false};
    std::atomic<bool> failed_{false};
    std::string       error_;
    mutable std::mutex error_mu_;

    std::mutex                mu_;
    std::condition_variable   writer_cv_;
    std::condition_variable   producer_cv_;
    std::thread               writer_thread_;
    std::atomic<bool>         writer_stop_{false};
    std::atomic<bool>         writer_running_{false};

    // Bounded lead window (ADR-0009): a producer that wants to enqueue blocks
    // when this_stream.last_queued_pts_us > other_stream.last_written_pts_us +
    // lead_window_us_ AND the OTHER stream isn't EOS. Defaults to ~1s.
    int64_t lead_window_us_     = 1'000'000;
    // Hard per-stream queue cap (memory safety belt): a runaway producer is
    // blocked once its queue reaches this size, regardless of lead-window math.
    size_t  max_queue_packets_  = 256;
};

}  // namespace ffmpeg
}  // namespace avf
