// ExportSession — drives a modal, deterministic A/V export (ADR-0009).
//
// Owns the whole export-side pipeline:
//   - a dedicated Compositor opened WITHOUT start_pumps() (synchronous pull),
//   - a dedicated Mixer (audio mirror of the Compositor),
//   - an AndroidVideoEncoder in Surface-input mode,
//   - an AndroidAudioEncoder accepting interleaved S16LE PCM,
//   - an FfmpegMuxSink (multi-sink-pad) writing the mp4,
//   - a master GL context shared with the Compositor, plus an EGLSurface over
//     the video encoder's input Surface that the video lockstep loop renders
//     onto.
//
// Cadence: video and audio run on independent grids. The video lockstep loop
// (worker thread) steps an output-grid time `T_out` by 1/framerate and blits
// the latest composited frame onto the encoder Surface. The audio lockstep
// loop (audio worker thread) pulls Mixer canonical f32 blocks and pushes
// them as S16 PCM to the AAC encoder. Both encoder src pads feed the same
// FfmpegMuxSink, whose internal writer thread interleaves packets by PTS.
//
// Modal: the caller (Editor) must tear down the preview timeline first — export
// and preview never run concurrently (get_frame_at must not be used while
// preview pumps own the VideoTracks).
//
// Threading: start() spawns the main worker thread; the main worker drives
// the video lockstep loop and spawns a dedicated audio worker. Progress and
// done callbacks fire on the main worker.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "avf/api/editor.h"        // ExportConfig
#include "avf/core/result.h"
#include "avf/platforms/android/compositor.h"   // EffectSpan
#include "avf/platforms/android/track_clip.h"

namespace avf {
namespace android {

class ExportSession {
public:
    using ProgressCallback = std::function<void(double normalized_progress)>;
    using DoneCallback     = std::function<void(bool success,
                                                const std::string& message)>;

    // proj_w/proj_h: the Project Resolution the export Compositor composites at
    // (ADR-0016); 0 for either falls back to the fixed default. The encoder
    // resolution is cfg.width/height — the composite is resampled into it.
    ExportSession(ExportConfig cfg, std::vector<TrackClip> clips,
                  std::vector<std::string> z_order, int proj_w, int proj_h);
    ~ExportSession();

    ExportSession(const ExportSession&)            = delete;
    ExportSession& operator=(const ExportSession&) = delete;

    void set_progress_callback(ProgressCallback cb) { progress_cb_ = std::move(cb); }
    void set_done_callback(DoneCallback cb)         { done_cb_ = std::move(cb); }

    // Global / per-track Effect Track spans (issue 0017/0018, ADR-0010). Export
    // must apply the SAME timeline effects as preview (preview sets these on its
    // own Compositor via Editor::prepare); without this the exported mp4 silently
    // drops every timeline effect. Call before start().
    void set_effect_spans(std::vector<EffectSpan> spans);

    // Boundary Transitions (ADR-0029). Export must blend the SAME transitions as
    // preview; without this the exported mp4 hard-cuts where preview dissolves.
    // Call before start().
    void set_transitions(std::vector<Transition> transitions);

    // Spawns the export worker thread and returns immediately. Completion is
    // reported via the done callback. Returns an error only if a worker is
    // already running.
    Result<void> start();

    // Request early cancellation; the worker stops at the next grid step,
    // finalises whatever was written, and fires done(success=false).
    void cancel() noexcept { cancel_.store(true, std::memory_order_release); }

    [[nodiscard]] bool running() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;

    ProgressCallback   progress_cb_;
    DoneCallback       done_cb_;
    std::atomic<bool>  cancel_{false};
    std::atomic<bool>  running_{false};
    std::thread        worker_;

    void run_();
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
