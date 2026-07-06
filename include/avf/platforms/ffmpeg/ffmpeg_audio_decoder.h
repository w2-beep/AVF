// FfmpegAudioDecoder — decodes compressed audio (AAC / MP3 / Opus / Vorbis /
// FLAC) with libavcodec (software) and emits canonical S16LE interleaved PCM.
// The software counterpart of android::AndroidAudioDecoder (MediaCodec); both
// implement the same BaseDecoder contract, so AudioTrackSource can pick either
// backend at open() time (ADR-0047).
//
// Why software: libavcodec has no hardware create/flush "warmup" (the ~1 frame
// of zeros MediaCodec emits past pts 0 at a source-0 clip start — issue 0027),
// is deterministic across devices, and frees a scarce hardware codec slot. The
// downstream contract is byte-for-byte identical to the hardware decoder.
//
// Accepts caps (sink pad):
//     audio/mpeg, mpegversion=4  (AAC-LC), mpegversion=1 (MP3)
//     audio/x-opus / audio/x-vorbis / audio/x-flac
//     audio/x-raw  (already-decoded PCM — converted via core/pcm_convert,
//                   no libavcodec involved)
//
// Emits caps (src pad):
//     audio/x-raw, format=S16LE, rate=<native>, channels=<native>,
//     layout=interleaved
#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "avf/base/base_decoder.h"
#include "avf/core/pcm_convert.h"

struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwrContext;

namespace avf {
namespace ffmpeg {

class FfmpegAudioDecoder final : public BaseDecoder {
public:
    explicit FfmpegAudioDecoder(std::string name);
    ~FfmpegAudioDecoder() override;

protected:
    Result<void> set_format(const CapsPtr& caps)               override;
    FlowReturn   handle_frame(const BufferPtr& encoded_packet) override;
    Result<void> drain()                                       override;

    StateChangeReturn change_state_ready_to_paused() override;
    StateChangeReturn change_state_paused_to_ready() override;

private:
    bool open_codec();
    void close_codec();
    // FlushStart: drop libavcodec's internal buffers so post-seek packets don't
    // mix with stale pre-seek samples. Runs on the upstream (demux) thread.
    void handle_flush_start();

    // Decode one AVPacket; drain every AVFrame it yields to the src pad.
    FlowReturn decode_and_emit(AVPacket* pkt);
    // Convert one decoded frame to S16LE interleaved (native rate/ch) and push.
    FlowReturn emit_frame(AVFrame* frame);
    // Raw-PCM passthrough (audio/x-raw sink caps): convert source layout to
    // S16LE via core/pcm_convert, no libavcodec. Mirrors the hardware decoder.
    FlowReturn handle_raw_pcm(const BufferPtr& packet);
    void       emit_raw_caps_once();

    // ---- config from caps ----
    int         codec_id_       = 0;      // AVCodecID, 0 == none/raw
    int32_t     sample_rate_    = 0;
    int32_t     channels_       = 0;
    std::vector<uint8_t> codec_data_;     // extradata (AudioSpecificConfig, …)

    bool        raw_passthrough_ = false;
    PcmFormat   raw_format_      = PcmFormat::S16LE;
    bool        emitted_raw_caps_ = false;

    // ---- libavcodec state ----
    AVCodecContext* ctx_   = nullptr;
    SwrContext*     swr_   = nullptr;     // input layout -> S16 interleaved
    AVPacket*       pkt_   = nullptr;
    AVFrame*        frame_ = nullptr;
    int             swr_in_fmt_ = -1;     // AVSampleFormat swr_ was built for

    // Running fallback pts (ns) when a frame carries no timestamp. Seek landing
    // and encoder-delay trimming are AudioTrackSource::skip_to's job (pts-based),
    // not this decoder's — same contract as the hardware AndroidAudioDecoder.
    int64_t     next_pts_ns_ = 0;
    bool        pts_inited_  = false;

    std::mutex  codec_mu_;   // guards ctx_/swr_ against FlushStart vs handle_frame
};

}  // namespace ffmpeg
}  // namespace avf
