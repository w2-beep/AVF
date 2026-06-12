// Editor — minimal timeline + compositor facade. Not a full NLE; scope is
// limited to "multiple clips per track + simple transitions + export".
//
// Current scope: single video track, MULTIPLE sequential clips (issue 0012)
// previewed through the AndroidGLVideoSink (MediaCodec → SurfaceTexture →
// effects → display) with the Compositor pull-tree root (ADR-0003/0008). Clips
// are placed on the timeline by timeline_start, trimmed by [source_in,
// source_out); gaps render black; per-clip audio plays sequentially. Multi-track
// compositing (0013) and start_export (0015) are stubbed (NotSupported).
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "avf/core/clock_time.h"
#include "avf/core/result.h"

namespace avf {

// A track's role in the timeline (issue 0016 / ADR-0010). Declaration order via
// add_track() is the z-order (bottom→top); kind selects how the track
// participates: a Video track's clips are composited (and their audio mixed),
// an Audio track is audio-only, an Effect track carries time-ranged effects
// instead of clips (Effect Track behaviour itself lands in issue 0017). Video
// is the default so the existing demo flow (no explicit declaration) keeps
// auto-appending media tracks.
enum class TrackKind { Video, Audio, Effect };

struct ClipDescriptor {
    std::string track_id;
    std::string source_uri;

    // Source-time trim: the half-open interval [source_in, source_out) within
    // the clip's OWN media that this clip plays. source_out == kClockTimeNone
    // means "to the end of the source" (resolved at prepare from the source
    // duration). The clip's on-screen length is (source_out - source_in).
    ClockTime   source_in{0};
    ClockTime   source_out{kClockTimeNone};

    // Position on the global timeline where source_in is placed. Clips on one
    // track must NOT overlap (prepare() rejects overlaps); gaps between clips
    // are allowed and render black.
    ClockTime   timeline_start{0};

    // Each name must be one of Editor::available_effects(). Unknown names cause
    // prepare() to fail (validated when the graph walks to PAUSED).
    std::vector<std::string> effects;

    // Linear audio gain applied to this clip's samples in the canonical domain
    // before the Mixer sums tracks (ADR-0007). 1.0 = unity; 0.0 = mute. Values
    // > 1.0 are allowed but the multi-track sum is soft-limited downstream so
    // amplifying past clipping costs headroom rather than producing wraparound.
    float gain = 1.0f;

    // Per-clip video opacity for the Compositor's "over" blend (ADR-0008,
    // issue 0013). Range [0.0, 1.0] (clamped on use); 1.0 = fully opaque,
    // 0.0 = fully transparent (lower tracks show through). Track order is the
    // z-order — later tracks composite on top — and `opacity` weights the
    // top-track contribution at each pixel. No-op for audio Mixer.
    float opacity = 1.0f;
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

    // Declare a track and its place in the z-order: declaration order is the
    // compositing order (bottom→top), later-declared tracks composite on top
    // (issue 0016). `kind` selects the track's role (default Video). Re-adding
    // an already-declared id is a no-op that does not change its position.
    // Clips reference an already-declared track; an add_clip() to an
    // undeclared track_id auto-appends a Video track at the top of the stack
    // (back-compat), so callers that never declare tracks keep working.
    Result<void> add_track(const std::string& track_id,
                           TrackKind kind = TrackKind::Video);
    Result<void> remove_track(const std::string& track_id);

    Result<void> add_clip(ClipDescriptor descriptor);

    // Add a time-ranged effect to an Effect Track (issue 0017 / ADR-0010).
    // `effect_track_id` is auto-declared as a TrackKind::Effect track if it
    // does not exist yet (declaring it explicitly first is also fine); an id
    // already declared as a non-Effect track is rejected. `effect` must be one
    // of available_effects(). The span covers timeline-time [start, end); for
    // this slice the scope is always `global` — while the playhead is inside
    // the span the WHOLE composited frame is re-processed by `effect`, and
    // outside it the effect is a pass-through. Call before prepare().
    Result<void> add_effect_span(const std::string& effect_track_id,
                                 const std::string& effect,
                                 ClockTime start, ClockTime end);

    Result<void> set_preview_surface(void* native_surface);

    // Set the timeline's composition rate (project fps) — the fixed rate at
    // which preview produces composited frames, independent of any source's
    // frame rate (ADR-0011). The playhead is sampled once per composition tick;
    // sources faster than this are sub-sampled, slower ones repeat. Default 30.
    // Clamped to [1, 240]. Takes effect on the next play(); safe any time.
    Result<void> set_project_fps(int fps);

    // --- Timeline preview (ADR-0004 go-forward API) ------------------------
    // prepare() opens the (first) clip for random access WITHOUT starting
    // playback. It builds the lean preview graph — a standalone audio push
    // branch that provides the master clock, plus the GL video sink brought up
    // for EGL/present only — and starts a single timeline worker that owns the
    // clip's VideoTrackSource (sharing the sink's GL context). Video is decoded by
    // the VideoTrackSource and presented as a 2D texture (with effects). After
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
    // VideoTrackSource frames (with effects) through the 2D path — seamless from the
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
