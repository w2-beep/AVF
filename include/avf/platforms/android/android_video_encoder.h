// AndroidVideoEncoder — H.264/H.265 hardware encoder backed by AMediaCodec.
//
// Input modes:
//   - Surface input (default, zero-copy):
//       Encoder creates an input surface via AMediaCodec_createInputSurface()
//       which is then handed to an AndroidCameraSrc (or any producer) so the
//       camera feeds frames directly onto the GPU side. handle_frame() is a
//       no-op in this mode — frames flow via the surface, not the sink pad.
//   - Buffer input (CPU upload):
//       The upstream element pushes raw YUV NV12 Buffers; the encoder copies
//       them into MediaCodec's input buffers. Higher overhead but flexible.
//
// Output: H.264 byte-stream NALUs (or H.265). Emits caps:
//     video/x-h264, stream-format=byte-stream, alignment=au, codec_data=<csd>
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>

#include "avf/base/base_encoder.h"
#include "avf/platforms/android/types.h"
#include "avf/system/task.h"

namespace avf {
namespace android {

enum class VideoEncoderInputMode : uint8_t {
    Surface = 0,
    Buffer  = 1,
};

struct VideoEncoderConfig {
    std::string mime         = "video/avc";   // or "video/hevc"
    int32_t     width        = 1280;
    int32_t     height       = 720;
    int32_t     bitrate_bps  = 4'000'000;
    int32_t     framerate    = 30;
    int32_t     i_frame_interval = 2;         // seconds between keyframes
    int32_t     color_format = 0x7F000789;    // COLOR_FormatSurface, ignored in Buffer mode
};

class AndroidVideoEncoder final : public BaseEncoder {
public:
    explicit AndroidVideoEncoder(std::string name);
    ~AndroidVideoEncoder() override;

    void set_config(VideoEncoderConfig cfg) { cfg_ = std::move(cfg); }
    void set_input_mode(VideoEncoderInputMode mode) noexcept { mode_ = mode; }

    // Available after change_state_ready_to_paused() in Surface mode.
    // The caller (typically AndroidCameraSrc) takes ownership of the returned
    // window reference and is responsible for releasing it.
    [[nodiscard]] NativeWindowHandle input_surface() const noexcept { return input_surface_; }

    // Public end-of-input signal for Surface-mode producers (e.g. the export
    // lockstep loop). Tells MediaCodec no more frames will arrive on the input
    // Surface; the codec drains its queued frames and emits an EOS-flagged
    // output, which propagates downstream as an EOS event. Safe to call once
    // after the last frame has been rendered onto the input Surface.
    void signal_eos() { signal_end_of_stream(); }

protected:
    Result<void> set_format(const CapsPtr& caps)               override;
    FlowReturn   handle_frame(const BufferPtr& raw_frame)      override;
    Result<void> drain()                                       override;

    StateChangeReturn change_state_ready_to_paused()   override;
    StateChangeReturn change_state_paused_to_playing() override;
    StateChangeReturn change_state_paused_to_ready()   override;

    // App signals "end of capture" by calling this. In Surface mode we must
    // use AMediaCodec_signalEndOfInputStream to drain properly.
    void signal_end_of_stream();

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

    // One encoded-output notification enqueued by on_output_available() and
    // drained by output_loop_() on output_task_.
    struct OutputEvent {
        int32_t  index  = -1;
        int64_t  pts_us = 0;
        uint32_t flags  = 0;
        int32_t  size   = 0;
    };

    // Encoder's own src-pad streaming task (GstTask equivalent): the ONLY place
    // that copies encoded NALUs out, pushes downstream, and releases codec
    // slots — always off the MediaCodec ALooper so AMediaCodec_flush() (and a
    // future seek/flush) can't deadlock against a release.
    void output_loop_();
    void process_output_(const OutputEvent& ev);

    bool create_codec();
    void destroy_codec();
    bool feed_one_input(const BufferPtr& packet);

    AMediaCodec*           codec_         = nullptr;
    NativeWindowHandle     input_surface_ = nullptr;
    VideoEncoderConfig     cfg_;
    VideoEncoderInputMode  mode_ = VideoEncoderInputMode::Surface;

    std::atomic<bool>      codec_started_{false};
    std::atomic<bool>      destroying_{false};
    std::mutex             input_lock_;
    std::deque<int32_t>    pending_input_indices_;

    // Output-event queue: on_output_available() (ALooper) only enqueues here;
    // output_task_ drains it and does all copy/push/release off the looper.
    std::mutex                 output_lock_;
    std::condition_variable    output_cv_;
    std::deque<OutputEvent>    output_q_;
    std::unique_ptr<Task>      output_task_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
