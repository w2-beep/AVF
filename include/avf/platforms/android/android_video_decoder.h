// AndroidVideoDecoder — hardware-accelerated video decoder via AMediaCodec.
//
// Modes:
//   - Surface output (default; zero-copy to display):
//       set_output_surface(ANativeWindow*) before READY. MediaCodec writes
//       decoded frames straight into the surface; finish_frame() pushes a
//       placeholder Buffer downstream carrying only timing.
//   - ImageReader output (CPU access; for filtering / re-encoding):
//       leave output surface unset. The decoder allocates an AImageReader
//       internally and copies each decoded image into a host-visible
//       Buffer (with NV12 caps).
//
// Accepts caps (sink pad):
//     video/x-h264, stream-format=byte-stream, alignment=au
//     video/x-h265, ...
// Codec is selected based on the structure name + codec_data.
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
#include "avf/platforms/android/android_video_frame_meta.h"
#include "avf/platforms/android/types.h"
#include "avf/system/task.h"

namespace avf {
namespace android {

enum class VideoDecoderOutputMode : uint8_t {
    Surface     = 0,  // Zero-copy direct render.
    ImageReader = 1,  // CPU-readable NV12 frames.
};

class AndroidVideoDecoder final : public BaseDecoder {
public:
    explicit AndroidVideoDecoder(std::string name);
    ~AndroidVideoDecoder() override;

    // Must be called BEFORE state moves past NULL.
    void set_output_surface(NativeWindowHandle window) noexcept { output_window_ = window; }
    void set_output_mode(VideoDecoderOutputMode mode) noexcept  { output_mode_ = mode; }

protected:
    // BaseDecoder hooks.
    Result<void> set_format(const CapsPtr& caps)               override;
    FlowReturn   handle_frame(const BufferPtr& encoded_packet) override;
    Result<void> drain()                                       override;

    // Element state hooks.
    StateChangeReturn change_state_ready_to_paused()   override;
    StateChangeReturn change_state_paused_to_ready()   override;

private:
    // Glue for AMediaCodecOnAsyncNotifyCallback.
    struct AsyncBridge;
    friend struct AsyncBridge;

    // Called from MediaCodec internal threads. MUST be pure notification only:
    // record the event and signal a worker. NEVER release/render/push here.
    // (See .cursor/rules/mediacodec-callback-thread.mdc — this is GStreamer's
    // amcvideodec model: the codec callback only wakes the src-pad task loop.)
    void on_input_available(int32_t index);
    void on_output_available(int32_t index, int64_t pts_us, uint32_t flags, int32_t size);
    void on_format_changed();
    void on_codec_error(int32_t status);

    // One decoded-output notification queued by on_output_available() and drained
    // by output_loop_() on output_task_. `gen` is the codec generation captured
    // at notify time so a release after a flush short-circuits correctly.
    struct OutputEvent {
        int32_t  index   = -1;
        int64_t  pts_us  = 0;
        uint32_t flags   = 0;
        int32_t  size    = 0;
        uint32_t gen     = 0;
    };

    // Decoder's own src-pad streaming task (GStreamer GstTask equivalent): the
    // ONLY place that builds Buffers, pushes downstream, and releases codec
    // slots. Runs off the MediaCodec ALooper so AMediaCodec_flush() — which
    // parks until the looper drains — can never deadlock against a release.
    void output_loop_();
    void process_output_(const OutputEvent& ev);
    void release_output_index_(int32_t index, uint32_t gen, bool render);

    // Helpers.
    bool   create_codec(const std::string& mime, int32_t width, int32_t height,
                        const uint8_t* csd0, size_t csd0_len);
    void   destroy_codec();
    bool   feed_one_input(const BufferPtr& packet);
    void   handle_flush_start();

    AMediaCodec*   codec_         = nullptr;
    AMediaFormat*  output_format_ = nullptr;
    AImageReader*  image_reader_  = nullptr;  // Only in ImageReader mode.

    // Shared with every emitted AndroidVideoFrameMeta so the sink can release
    // codec output buffers without owning the codec. See header doc on the
    // meta for the lifetime / gen contract.
    std::shared_ptr<AndroidVideoFrameMeta::CodecHandle> codec_handle_;

    NativeWindowHandle      output_window_ = nullptr;
    VideoDecoderOutputMode  output_mode_   = VideoDecoderOutputMode::Surface;

    // Input-index queue: when input is available, we cache the index and try
    // to pair it with the next packet on the next handle_frame() call.
    std::mutex              input_lock_;
    std::condition_variable input_cv_;
    std::deque<int32_t>     pending_input_indices_;

    // Serialises the codec INPUT I/O section (getInputBuffer/memcpy/
    // queueInputBuffer in feed_one_input) against AMediaCodec_flush() and the
    // stop/delete in destroy_codec(). Without it, a flush/teardown could reclaim
    // an input buffer between getInputBuffer() and the memcpy -> SIGSEGV in
    // __memcpy. Deliberately SEPARATE from input_lock_: this mutex is NEVER taken
    // by the ALooper callbacks (on_input_available/on_output_available), so
    // holding it across AMediaCodec_flush()/stop() (which drain the looper) can
    // never deadlock the looper.
    std::mutex              codec_io_lock_;

    // Output-event queue: on_output_available() (ALooper) only enqueues here;
    // output_task_ drains it and does all the real work off the looper.
    std::mutex                 output_lock_;
    std::condition_variable    output_cv_;
    std::deque<OutputEvent>    output_q_;
    std::unique_ptr<Task>      output_task_;
    // Transient codec flush in progress (handle_flush_start). feed_one_input
    // BLOCKS while set — the packet is valid and must be fed once the flush
    // completes, not dropped or busy-retried.
    std::atomic<bool>       flushing_input_{false};
    // Codec is being torn down (destroy_codec). feed_one_input bails out FAST so
    // we never touch a codec that is about to be deleted. Distinct from
    // flushing_input_ precisely because the two want opposite feed behaviour
    // (wait vs. abort).
    std::atomic<bool>       destroying_{false};

    std::atomic<bool>     codec_started_{false};
    std::atomic<bool>     eos_signaled_{false};
    std::atomic<uint64_t> diag_in_{0};
    std::atomic<uint64_t> diag_in_avail_{0};
    std::atomic<uint64_t> diag_out_{0};
    std::atomic<uint64_t> diag_feed_timeout_{0};

    // Cached format (from caps).
    int32_t              width_  = 0;
    int32_t              height_ = 0;
    std::string          mime_;
    std::vector<uint8_t> codec_data_;  // avcC / hvcC bytes for csd-0.
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
