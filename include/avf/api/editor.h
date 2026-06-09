// Editor — minimal timeline + compositor facade. Not a full NLE; scope is
// limited to "multiple clips per track + simple transitions + export".
//
// P1 scope (current): single-track / single-clip preview through the
// AndroidGLVideoSink (MediaCodec → SurfaceTexture → effects → display).
// add_clip beyond the first call returns NotSupported in P1.
// Multi-clip switching, multi-track compositing and start_export are
// stubbed (NotSupported) until subsequent phases.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "avf/core/clock_time.h"
#include "avf/core/result.h"

namespace avf {

struct ClipDescriptor {
    std::string track_id;
    std::string source_uri;
    ClockTime   t_start;
    ClockTime   t_end;
    // P1: each name must be one of Editor::available_effects(). Unknown
    // names cause prepare() to fail (validated when the graph walks to PAUSED).
    std::vector<std::string> effects;
};

struct ExportConfig {
    std::string output_url;
    std::string video_encoder = "h264";
    std::string audio_encoder = "aac";
    int         video_bitrate = 8'000'000;
    int         audio_bitrate = 192'000;
    int         width         = 1920;
    int         height        = 1080;
    int         framerate     = 30;
};

class Editor {
 public:
    Editor();
    ~Editor();

    Editor(const Editor&)            = delete;
    Editor& operator=(const Editor&) = delete;

    Result<void> add_track(const std::string& track_id);
    Result<void> remove_track(const std::string& track_id);

    Result<void> add_clip(ClipDescriptor descriptor);

    Result<void> set_preview_surface(void* native_surface);

    // --- Timeline preview (ADR-0004 go-forward API) ------------------------
    // prepare() opens the (first) clip for random access WITHOUT starting
    // playback. It builds the lean preview graph — a standalone audio push
    // branch that provides the master clock, plus the GL video sink brought up
    // for EGL/present only — and starts a single timeline worker that owns the
    // clip's TrackSource (sharing the sink's GL context). Video is decoded by
    // the TrackSource and presented as a 2D texture (with effects). After
    // prepare(), seek() lands the exact frame while paused: the
    // "import → seek without preview" flow. Idempotent. Android-only.
    Result<void> prepare();

    // Seek the prepared timeline to source-time T. State-dependent: while
    // paused it lands on the exact frame covering T (with effects) and holds;
    // while playing it lands on T and auto-resumes from there with audio
    // re-anchoring (issue 0006). Calls coalesce (latest target wins) and run
    // single-flight on the timeline worker, so the UI may call it as fast as
    // the user drags. Requires prepare() first.
    Result<void> seek(ClockTime position);

    // Clock-paced play/pause of the prepared timeline (issue 0005, ADR-0004).
    // play() starts the standalone audio branch (the master clock) and advances
    // the timeline cursor at frame rate paced off that clock, presenting
    // TrackSource frames (with effects) through the 2D path — seamless from the
    // last seeked frame, no backward keyframe jump. pause() stops the advance
    // and HOLDS the current frame without flushing: the decoder parks under
    // back-pressure so resume is instant (no re-decode). Both require prepare().
    // play-from-arbitrary-T with audio re-anchor (seek-while-playing) is 0006;
    // 0005 plays forward from the current cursor (clean case: from 0).
    Result<void> play();
    Result<void> pause();

    // Frame-step the prepared timeline while paused (issue 0007, ADR-0004).
    // step(+n) advances n frames forward, step(-n) n frames backward, by exact
    // decoded neighbour frames (frame-rate independent — correct on VFR clips),
    // NOT a fixed ms offset. Requires prepare(). Paused-only: returns
    // InvalidState while playing (the UI pauses first; seek is the
    // play-time cursor move). Rapid repeated calls accumulate (signed) and
    // coalesce on the timeline worker, so the net displacement is applied;
    // step(0) is a no-op. Stepping forward past EOS holds the last frame;
    // stepping backward past the start clamps to the first frame. A step while
    // paused moves the cursor, so a following play() re-anchors audio to it
    // (same path as a paused seek).
    Result<void> step(int frames);

    // Duration of the prepared clip (kClockTimeNone until prepared).
    [[nodiscard]] ClockTime duration() const;

    // Current timeline playhead — the last frame applied by the timeline
    // worker (seek / step / paced play). Returns kClockTimeNone until the
    // first frame has been presented. Returns ClockTime directly (never an
    // InvalidState error) so a UI poll loop can pull cheaply without branching
    // on Result. Safe to call from any thread.
    [[nodiscard]] ClockTime position() const;

    // Built-in effect names available to ClipDescriptor::effects. Stable
    // across the process. Platform-agnostic enumerator: on non-Android
    // builds the list is empty (preview is Android-only in P1).
    [[nodiscard]] std::vector<std::string> available_effects() const;

    using ProgressCallback = std::function<void(double normalized_progress)>;
    using DoneCallback     = std::function<void(bool success, const std::string& message)>;

    Result<void> start_export(ExportConfig config,
                              ProgressCallback progress_cb,
                              DoneCallback     done_cb);

    // --- preview callbacks (mirror avf::Player so wiring is symmetric) -----
    using ErrorCallback              = std::function<void(int code, const std::string& message)>;
    using EosCallback                = std::function<void()>;
    using FirstFrameRenderedCallback = std::function<void()>;

    void on_error(ErrorCallback cb);
    void on_eos(EosCallback cb);
    void on_first_frame_rendered(FirstFrameRenderedCallback cb);

 private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace avf
