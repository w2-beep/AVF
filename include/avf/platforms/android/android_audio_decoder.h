// AndroidAudioDecoder — decodes compressed audio (AAC / Opus / MP3) using
// AMediaCodec and emits raw PCM buffers downstream.
//
// Accepts caps (sink pad):
//     audio/mpeg, mpegversion=4, rate=<int>, channels=<int>  (AAC-LC)
//     audio/x-opus, ...
//
// Emits caps (src pad):
//     audio/x-raw, format=S16LE, rate=<int>, channels=<int>, layout=interleaved
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "avf/base/base_decoder.h"
#include "avf/platforms/android/types.h"
#include "avf/system/task.h"

namespace avf {
namespace android {

class AndroidAudioDecoder final : public BaseDecoder {
public:
    explicit AndroidAudioDecoder(std::string name);
    ~AndroidAudioDecoder() override;

protected:
    Result<void> set_format(const CapsPtr& caps)               override;
    FlowReturn   handle_frame(const BufferPtr& encoded_packet) override;
    Result<void> drain()                                       override;

    StateChangeReturn change_state_ready_to_paused() override;
    StateChangeReturn change_state_paused_to_ready() override;

private:
    struct AsyncBridge;
    friend struct AsyncBridge;

    // Called from MediaCodec's ALooper. MUST be pure notification only: record
    // the event and wake output_task_. NEVER copy/push/release here — that work
    // belongs on the src-pad streaming task. See
    // .cursor/rules/mediacodec-callback-thread.mdc (GStreamer amc model).
    void on_input_available(int32_t index);
    void on_output_available(int32_t index, int64_t pts_us, uint32_t flags, int32_t size);
    void on_codec_error(int32_t status);

    // One decoded-output notification enqueued by on_output_available() and
    // drained by output_loop_() on output_task_.
    struct OutputEvent {
        int32_t  index  = -1;
        int64_t  pts_us = 0;
        uint32_t flags  = 0;
        int32_t  size   = 0;
    };

    // Decoder's own src-pad streaming task (GstTask equivalent): the ONLY place
    // that copies output PCM out, pushes downstream, and releases codec slots —
    // always off the MediaCodec ALooper so AMediaCodec_flush() can't deadlock.
    void output_loop_();
    void process_output_(const OutputEvent& ev);

    bool create_codec();
    void destroy_codec();
    bool feed_one_input(const BufferPtr& packet);
    void handle_flush_start();

    // Raw-PCM passthrough. Containers like .mov/.wav can carry uncompressed PCM,
    // which has no MediaCodec decoder — the samples are already decoded. In that
    // case we bypass MediaCodec entirely and convert the source sample format to
    // the canonical S16LE interleaved the rest of the audio path expects, doing
    // it synchronously on the upstream thread inside handle_frame().
    enum class RawFormat { S16LE, S16BE, S24LE, S24BE, S32LE, S32BE, F32LE, U8 };
    FlowReturn handle_raw_pcm(const BufferPtr& packet);
    void       convert_to_s16le(const uint8_t* src, size_t n,
                                std::vector<int16_t>& out) const;

    AMediaCodec* codec_ = nullptr;
    std::atomic<bool> codec_started_{false};

    std::mutex              input_lock_;
    std::condition_variable input_cv_;
    std::deque<int32_t>     pending_input_indices_;
    // Transient AMediaCodec_flush in progress: feed_one_input WAITS for it to
    // clear (the packet is valid, fed once the flush completes), it does not
    // drop or busy-retry.
    std::atomic<bool>       flushing_input_{false};
    // Codec is being torn down (destroy_codec). feed_one_input bails out FAST so
    // we never touch a codec that is about to be deleted. Distinct from
    // flushing_input_ precisely because the two want opposite feed behaviour
    // (wait vs. abort).
    std::atomic<bool>       destroying_{false};

    // Output-event queue: on_output_available() (ALooper) only enqueues here;
    // output_task_ drains it and does all copy/push/release off the looper.
    std::mutex                 output_lock_;
    std::condition_variable    output_cv_;
    std::deque<OutputEvent>    output_q_;
    std::unique_ptr<Task>      output_task_;

    std::string mime_;
    bool        raw_passthrough_ = false;   // true => PCM, no MediaCodec
    RawFormat   raw_format_      = RawFormat::S16LE;
    int32_t     sample_rate_ = 48000;
    int32_t     channels_    = 2;
    std::vector<uint8_t> codec_data_;  // CSD-0 for AAC (AudioSpecificConfig).
    bool                 emitted_raw_caps_ = false;

    std::atomic<uint64_t> diag_in_{0};
    std::atomic<uint64_t> diag_out_{0};
    std::atomic<uint64_t> diag_feed_timeout_{0};
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
