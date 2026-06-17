// AndroidAudioEncoder — AAC hardware encoder backed by AMediaCodec (Buffer
// input). The audio mirror of AndroidVideoEncoder's Buffer-input mode.
//
// Input  (sink pad / feed_pcm):
//     audio/x-raw, format=S16LE, rate=<int>, channels=<int>, layout=interleaved
//   Each pushed Buffer is interleaved 16-bit little-endian PCM whose PTS is in
//   nanoseconds on the timeline clock — usually one Mixer canonical block
//   (kAudioBlockFrames frames) at a time, but smaller tail blocks are fine.
//
// Output (src pad):
//     audio/mpeg, mpegversion=4, rate=<int>, channels=<int>, codec_data=<csd>
//   The first emitted Buffer is flagged HeaderConfig and carries the AAC
//   AudioSpecificConfig (csd-0). Subsequent Buffers are raw access units (no
//   ADTS), monotonic PTS, ready for an MP4 muxer to take verbatim.
//
// Threading: same MediaCodec callback discipline as the rest of the Android
// backend (.cursor/rules/mediacodec-callback-thread.mdc). The codec ALooper
// callbacks are pure notifications; output_task_ does all copy-out / push /
// release off the looper. feed_pcm() blocks on a free input slot — it is
// driven by the export audio worker (NEVER the UI thread).
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>

#include "avf/base/base_encoder.h"
#include "avf/platforms/android/types.h"
#include "avf/system/task.h"

namespace avf {
namespace android {

struct AudioEncoderConfig {
    std::string mime         = "audio/mp4a-latm";  // AAC
    int32_t     sample_rate  = 48000;
    int32_t     channels     = 2;
    int32_t     bitrate_bps  = 192'000;
    int32_t     aac_profile  = 2;                   // OMX AAC Object Type LC
};

class AndroidAudioEncoder final : public BaseEncoder {
public:
    explicit AndroidAudioEncoder(std::string name);
    ~AndroidAudioEncoder() override;

    void set_config(AudioEncoderConfig cfg) { cfg_ = std::move(cfg); }

    // End-of-input. Queues an EOS-flagged input buffer; the codec drains
    // queued samples, emits an EOS-flagged output, which propagates as an
    // EOS event downstream. Safe to call once after the last PCM block.
    void signal_eos() { signal_end_of_stream(); }

    // Direct CPU feed for callers that don't have an upstream Element to push
    // PCM through the sink pad (e.g. ExportSession). Routes to handle_frame()
    // — same blocking, same back-pressure as the chain_fn path.
    FlowReturn feed_pcm(const BufferPtr& pcm) { return handle_frame(pcm); }

protected:
    Result<void> set_format(const CapsPtr& caps)               override;
    FlowReturn   handle_frame(const BufferPtr& raw_frame)      override;
    Result<void> drain()                                       override;

    StateChangeReturn change_state_ready_to_paused()   override;
    StateChangeReturn change_state_paused_to_playing() override;
    StateChangeReturn change_state_paused_to_ready()   override;

    void signal_end_of_stream();

private:
    struct AsyncBridge;
    friend struct AsyncBridge;

    // Pure notifications — only record the event and wake output_task_. NEVER
    // copy/push/release on the codec ALooper.
    void on_input_available(int32_t index);
    void on_output_available(int32_t index, int64_t pts_us, uint32_t flags, int32_t size);
    void on_codec_error(int32_t status);

    struct OutputEvent {
        int32_t  index  = -1;
        int64_t  pts_us = 0;
        uint32_t flags  = 0;
        int32_t  size   = 0;
    };

    void output_loop_();
    void process_output_(const OutputEvent& ev);

    bool create_codec();
    void destroy_codec();
    bool feed_one_input(const BufferPtr& packet);

    AMediaCodec*           codec_ = nullptr;
    AudioEncoderConfig     cfg_;

    std::atomic<bool>      codec_started_{false};
    std::atomic<bool>      destroying_{false};

    std::mutex             input_lock_;
    std::condition_variable input_cv_;
    std::deque<int32_t>    pending_input_indices_;

    std::mutex                 output_lock_;
    std::condition_variable    output_cv_;
    std::deque<OutputEvent>    output_q_;
    std::unique_ptr<Task>      output_task_;

    bool emitted_caps_ = false;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
