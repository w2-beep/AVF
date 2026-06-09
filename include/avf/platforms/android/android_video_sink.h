// AndroidVideoSink — terminal video consumer for direct-to-Surface playback.
//
// Pacing model:
//   - SurfaceFlinger is the clock master. For every frame we compute the
//     wall_target from PTS + Segment + base_time, then call
//     AMediaCodec_releaseOutputBufferAtTime(idx, wall_target). The display
//     latches at the next vsync >= wall_target. render() never sleeps.
//   - In steady state codec produces ahead of display, so SurfaceFlinger
//     ends up holding ~10-15 future-timestamped frames in ACQUIRED state.
//     The pixel memory is the codec/surface pool which is allocated
//     up-front, so this lead is bounded, not unbounded — but it does add
//     ~400-500ms latency to seek/pause/rate-change. The right fix for
//     that is codec.flush() on user input (TODO), not sink-side wait —
//     waiting in render() pins codec slots and deadlocks the pool. See
//     the "banned-throttle" note in android_video_sink.cc.
//
// Variable rate (fast-forward / slow-motion):
//   - Honoured via Segment.rate (set by demuxer / Player::set_rate). The
//     formula running_time = base + (pts - start) / rate scales SurfaceFlinger
//     presentation cadence transparently. Audio handling at non-1.0 rates is
//     the audio sink's responsibility (mute / pitch-correct / passthrough).
//
// Out of scope (deliberately):
//   - Pixel access, GL compositing, filters, multi-track blending. Direct
//     Surface mode never sees pixels; the codec blits straight to SurfaceFlinger.
//     For an editor preview (CapCut-style) we need a second sink that swaps
//     this entire pipeline for MediaCodec → SurfaceTexture → EGL effect chain
//     → eglSwapBuffers. That sink will live next to this one (see notes in
//     the chat history; planned name: AndroidGLVideoSink).
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <atomic>
#include <condition_variable>
#include <mutex>

#include "avf/base/base_sink.h"
#include "avf/core/event.h"
#include "avf/platforms/android/types.h"

namespace avf {
namespace android {

class AndroidVideoSink final : public BaseSink {
public:
    explicit AndroidVideoSink(std::string name);
    ~AndroidVideoSink() override;

    // App provides this from a SurfaceView / TextureView / ImageReader.
    void set_target_surface(NativeWindowHandle window) noexcept { window_ = window; }
    [[nodiscard]] NativeWindowHandle target_surface() const noexcept { return window_; }

    // Stats — useful for app HUD/log.
    [[nodiscard]] uint64_t frames_rendered() const noexcept {
        return frames_rendered_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t frames_dropped() const noexcept {
        return frames_dropped_.load(std::memory_order_acquire);
    }

    [[nodiscard]] ClockTime current_position() const noexcept;

protected:
    // Element state hooks.
    StateChangeReturn change_state_ready_to_paused()   override;
    StateChangeReturn change_state_paused_to_playing() override;
    StateChangeReturn change_state_playing_to_paused() override;
    StateChangeReturn change_state_paused_to_ready()   override;

    // BaseSink hooks.
    FlowReturn preroll(const BufferPtr& buffer) override;
    FlowReturn render(const BufferPtr& buffer)  override;

private:
    void install_pad_callbacks();
    static bool on_event(Pad* pad, EventPtr event);

    void emit_qos(ClockTime jitter_ns);

    NativeWindowHandle      window_ = nullptr;
    std::atomic<uint64_t>   frames_rendered_{0};
    std::atomic<uint64_t>   frames_dropped_{0};
    std::atomic<uint64_t>   render_calls_{0};
    std::atomic<int64_t>    last_render_ns_{0};

    // Stream-time (PTS) of the most recent frame actually put on the surface,
    // or -1 when none yet. While not PLAYING (preview / user pause) the
    // playback clock keeps free-running for video-only sources, so the live
    // clock-based position would keep climbing even though the picture is
    // frozen. current_position() returns this latched value instead so the
    // UI progress bar stays put; a seek-while-paused refreshes it via the
    // preview frame surfaced in preroll().
    std::atomic<int64_t>    last_shown_pts_ns_{-1};

    mutable std::mutex      pos_mu_;
    ClockTime               base_time_{kClockTimeNone};
    Segment                 segment_{};
    std::atomic<bool>       need_rebase_{false};
    std::atomic<int64_t>    rebase_time_ns_{0};        
    std::atomic<bool>       pending_async_done_{false};
    std::atomic<uint32_t>   last_flush_seqnum_{0};

    // Audio-master PLL. Render-thread-only fields (no atomics needed; the
    // run loop serialises chain()). Captured on the first sync_anchor()
    // success after each rebase; preserves the A/V offset chosen at rebase
    // while letting subsequent slews track only audio device clock drift.
    bool                    pll_initialised_     = false;
    int64_t                 pll_base_offset_ns_  = 0;
    std::atomic<uint64_t>   pll_resyncs_{0};

    mutable std::mutex      render_mu_;
    std::condition_variable render_cv_;
    std::atomic<bool>       flushing_{false};

    // Preview / preroll gating.
    //
    // first_preroll_done_: false on entry into PAUSED (either from Ready at
    //   prepare time, or after a FlushStop). The first buffer arriving in
    //   PAUSED is rendered onto the surface so the user sees content instead
    //   of a black hole; subsequent buffers in PAUSED are dropped back to the
    //   codec (release_now(render=false)) — see comment in preroll() for why
    //   we MUST NOT block the chain thread waiting for play().
    std::atomic<bool>       first_preroll_done_{false};
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
