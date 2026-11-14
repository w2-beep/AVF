// FfmpegDemux — universal container demuxer backed by libavformat.
//
// Capable of parsing every container FFmpeg supports (mp4, mov, flv, mpegts,
// mkv, webm, mp3, aac, wav, …) and every transport URL libavformat can open
// (file:, http://, https://, rtsp://, rtmp://, srt://, ...).
//
// Topology
// --------
//   - 0 sink pads. The demuxer opens the source itself by URL.
//   - N src pads created dynamically on open, named "video_0", "audio_0", ...
//
// Output stream format
// --------------------
//   * H.264 / H.265 packets are converted to Annex-B (4-byte length prefix
//     replaced with 0x00000001 start codes) via the FFmpeg bitstream filter.
//     Caps published: video/x-h264, stream-format=byte-stream, alignment=au.
//     SPS+PPS are also prepended into the first packet so decoders that have
//     no codec_data (Caps-only) still receive them inline.
//   * AAC packets are passed through; codec_data carries AudioSpecificConfig.
//   * Other codecs are passed through unmodified.
//
// Threading
// ---------
// A dedicated avf::Task drives a single av_read_frame() loop. Downstream
// chain_fn provides natural backpressure; pause/resume map onto the AVF
// state machine (PAUSED keeps the file open, the task is paused at the
// READY → PAUSED boundary and started in PLAYING).
#pragma once

#include <atomic>
#include <mutex>
#include <memory>
#include <string>
#include <vector>

#include "avf/core/element.h"
#include "avf/core/pad.h"
#include "avf/core/result.h"
#include "avf/system/task.h"

struct AVFormatContext;
struct AVIOContext;
struct AVPacket;
struct AVBSFContext;
struct AVStream;

namespace avf {
namespace ffmpeg {

class FfmpegDemux final : public Element {
public:
    explicit FfmpegDemux(std::string name);
    ~FfmpegDemux() override;

    // Configure before NULL → READY. After that the source is locked in.
    // The two setters are mutually exclusive: whichever is called last
    // wins (calling set_source_fd clears the URL, and vice versa).
    void set_source_url(std::string url) {
        url_ = std::move(url);
        fd_  = -1;
    }
    // Caller retains ownership of the fd. The descriptor must remain
    // valid for the duration of READY..NULL; FFmpeg dup()s nothing —
    // it reads/seeks directly. Use this when no real filesystem path is
    // available (e.g. SAF content:// pipes, in-memory videos, custom IO).
    void set_source_fd(int fd) {
        fd_ = fd;
        url_.clear();
    }

    // Convenience accessors. nullptr if the corresponding stream is absent
    // or open_input() has not yet run.
    [[nodiscard]] Pad* video_pad() const noexcept { return video_pad_; }
    [[nodiscard]] Pad* audio_pad() const noexcept { return audio_pad_; }

    [[nodiscard]] ClockTime duration() const noexcept;

    // The greatest video keyframe pts <= `target` from the container's index
    // (ADR-0045), or kClockTimeNone when no usable index exists (indexless
    // containers) — the caller then degrades to an ordinary keyframe seek. Read
    // only; call while the read task is parked (get_frame_at holds it paused).
    [[nodiscard]] ClockTime floor_keyframe(ClockTime target) const noexcept;

    // Nominal video frame duration in nanoseconds from the stream's frame rate,
    // or 0 when unknown. Used to compare forward-decode vs seek cost (ADR-0045).
    [[nodiscard]] int64_t video_frame_duration_ns() const noexcept;

    // Public seek entry point. Queues a backward-search seek to the given
    // position; the next iteration of the read loop applies it and fans
    bool seek(ClockTime position, uint32_t seqnum = 0);

    // Block until the read task has APPLIED the seek identified by `seqnum`
    // (av_seek_frame ran and its post-seek state is committed), or timeout_ms
    // elapses. Decoupled from FLUSH_STOP: FLUSH_STOP clears downstream flushing
    // as it propagates, while this predicate reflects the demux's own commit
    // point, so a caller can confirm (and bound) a seek without depending on the
    // flush event ever reaching it. Returns false on timeout.
    bool wait_seek_applied(uint32_t seqnum, int timeout_ms);

    // Kicks the initial-preroll pump: spins up the read task with both
    // wait_*_preroll_ flags armed so the demuxer forwards exactly one
    // keyframe per present stream then self-pauses. Used by Player to
    // surface a preview frame while the pipeline sits in PAUSED — must
    // be called AFTER all downstream pads have been linked (otherwise the
    // preroll keyframe lands on a NotLinked pad and is silently dropped).
    // Idempotent.
    void start_initial_preroll();

    void set_loop(bool loop) noexcept {
        loop_.store(loop, std::memory_order_release);
    }
    [[nodiscard]] bool loop() const noexcept {
        return loop_.load(std::memory_order_acquire);
    }

protected:
    StateChangeReturn change_state_null_to_ready()      override;
    StateChangeReturn change_state_ready_to_paused()    override;
    StateChangeReturn change_state_paused_to_playing()  override;
    StateChangeReturn change_state_playing_to_paused()  override;
    StateChangeReturn change_state_paused_to_ready()    override;
    StateChangeReturn change_state_ready_to_null()      override;

private:
    bool open_input();
    void close_input();

    // After avformat_find_stream_info(), create src pads for each interesting
    // stream and publish Caps via CAPS events.
    void create_src_pads_and_caps();

    // Bit-stream filter wiring (mp4-style H.264/H.265 -> Annex-B).
    bool init_bitstream_filter(AVStream* stream, AVBSFContext** out_bsf);

    // Task body — runs av_read_frame in a loop.
    void run_loop();

    FlowReturn forward_packet(AVPacket* pkt, int stream_index);

    // Upstream event handler (Seek, FlushStop, ...) installed on every src
    // pad. Returns true if handled.
    static bool on_src_event(Pad* pad, EventPtr event);
    bool        handle_seek(int64_t pos_ns, uint32_t seqnum);

    void emit_segment_on_pad(Pad* pad, int64_t start_ns, int64_t base_ns,
                             uint32_t seqnum) const;

    // ---------- state ----------
    AVFormatContext* fmt_ctx_              = nullptr;
    int              video_stream_index_   = -1;
    int              audio_stream_index_   = -1;

    Pad*             video_pad_            = nullptr;
    Pad*             audio_pad_            = nullptr;

    AVBSFContext*    video_bsf_            = nullptr;  // mp4toannexb or null

    std::unique_ptr<Task>  task_;
    std::atomic<bool>      eos_emitted_{false};
    // Push counters for diagnosing premature-EOS / drop scenarios.
    std::atomic<int64_t>   diag_video_pushed_{0};
    std::atomic<int64_t>   diag_audio_pushed_{0};
    // Pre-seek packets rejected by a flushing downstream queue during a seek's
    // flush window — expected and benign (stale data, dropped on purpose).
    // Counted only to throttle the otherwise-spammy per-packet warn.
    std::atomic<int64_t>   diag_flush_drop_{0};
    std::atomic<bool>      seek_pending_{false};
    std::atomic<int64_t>   seek_target_us_{0};
    std::atomic<uint32_t>  seek_seqnum_{0};

    // Last seek the read task actually applied (av_seek_frame succeeded). Set
    // before FLUSH_STOP is emitted, so wait_seek_applied() can confirm a seek
    // independently of the flush event's propagation through the pads.
    std::atomic<uint32_t>   applied_seqnum_{0};
    std::mutex              applied_mu_;
    std::condition_variable applied_cv_;

    int64_t                current_segment_start_ns_ = 0;
    int64_t                accumulated_base_ns_      = 0;
    std::atomic<int64_t>   last_emitted_pts_ns_{0};

    std::atomic<bool>      loop_{false};
    std::atomic<bool>      seek_preroll_pause_pending_{false};
    bool                   wait_video_preroll_ = false;
    bool                   wait_audio_preroll_ = false;
    // Packets forwarded since the last wait_*_preroll_ arming. Run-loop only,
    // doesn't need to be atomic. Decoupled from diag_video_pushed_ (which is
    // cumulative across the player lifetime) so seek-with-preroll re-runs the
    // pipeline-fill phase from scratch.
    int64_t                preroll_video_count_ = 0;

    // Serialises the read task's "self-pause after kPrerollVideoPackets" with
    // change_state_paused_to_playing()'s task_->resume(). Without this lock,
    // a video-only pipeline can race: pipeline -> PLAYING reaches the demuxer
    // in microseconds (very short propagation chain), so resume() may fire
    // BEFORE the read task self-pauses, then run_loop pauses with nobody left
    // to wake it up — preview stalls after exactly 8 rendered frames. The
    // armed flag is flipped to true under the mutex before resume() is called;
    // run_loop's pause block re-checks it under the mutex and skips the pause
    // if PLAYING has already been requested.
    std::mutex             preroll_pause_mu_;
    bool                   preview_play_armed_ = false;

    // Serialises the read task's park-on-EOF against handle_seek()'s resume().
    // Without it a seek that lands as the read task hits EOF can be lost: the
    // task self-parks AFTER resume() already fired as a no-op (it was still
    // Started), so seek_pending_ stays true with nobody left to run_loop() it --
    // FLUSH_START has already been emitted downstream but its matching
    // FLUSH_STOP never comes, and the audio worker parks in wait_flushed()
    // forever (silent preview).
    std::mutex              park_mu_;

    std::string            url_;

    // Custom-IO source. fd_ is borrowed (not owned); when set, open_input()
    // wires an AVIOContext around it instead of letting libavformat parse
    // url_ through its protocol layer.
    int                    fd_         = -1;
    AVIOContext*           avio_ctx_   = nullptr;
    unsigned char*         avio_buf_   = nullptr;
};

}  // namespace ffmpeg
}  // namespace avf
