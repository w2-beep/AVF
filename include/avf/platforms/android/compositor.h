// Compositor — root of the editing core's by-time video pull tree (ADR-0003).
//
// Consumers (the timeline worker for preview, the lockstep loop for export)
// pull the Compositor by time and own the pacing; the Compositor maps
// timeline-time -> source-time per active track, fans out to the per-clip
// VideoTrackSources, and blends them in z-order into one output frame.
//
// Rollout (ADR-0008):
//   - issue 0011: the Compositor is the pull-tree root.
//   - issue 0012 (current): the Compositor drives ONE VideoTrack that sequences
//     multiple clips (clip activation budget, gaps render black). Still a single
//     track, so the Compositor is a pass-through over that VideoTrack.
//   - issue 0013: fan out to N tracks, z-order "over" + per-clip opacity.
//
// Like VideoTrackSource, the pull methods BLOCK (they drive the codec) and must be
// called on a timeline worker thread, never the UI thread.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <memory>
#include <string>

#include <vector>

#include "avf/api/editor.h"          // EffectInstance (issue 0019 / ADR-0012)
#include "avf/core/clock_time.h"
#include "avf/core/result.h"
#include "avf/platforms/android/video_track.h"
#include "avf/platforms/android/video_track_source.h"

namespace avf {
namespace android {

// A time-ranged effect on an Effect Track (issue 0017 / 0018 / ADR-0010).
// `effect` carries the definition name + per-instance param overrides
// (issue 0019 / ADR-0012). The span covers timeline-time [start, end);
// outside the range the effect is a pass-through.
//
// `target_track_id` is the explicit Scope (ADR-0010, the 作用对象 axis):
//   - empty       → global: re-process the whole composited frame.
//   - non-empty   → track:<id>: re-process that one track's picture before
//                   it is composited with the others (issue 0018).
// The Editor validates the id at add_effect_span time; the Compositor
// matches it against Compositor::Impl::PerTrack::id at composite time.
struct EffectSpan {
    EffectInstance effect;
    ClockTime      start{0};
    ClockTime      end{0};
    std::string    target_track_id;
};

class Compositor {
public:
    explicit Compositor(std::string name);
    ~Compositor();

    Compositor(const Compositor&)            = delete;
    Compositor& operator=(const Compositor&) = delete;

    // --- configuration (single-track slice; call before open()) ------------
    // The track's clips and the shared EGL context (the display sink's), so
    // cached/blitted textures present without a copy. Multi-track (a set of
    // Tracks blended in z-order) arrives in issue 0013.
    void set_clips(std::vector<TrackClip> clips);

    // Explicit z-order of tracks, bottom→top (issue 0016). When set, open()
    // creates and composites Tracks in this order instead of the clips'
    // first-seen track_id order. ids are normalised the same way as clips (an
    // empty track_id is "track-0"); ids with no clips are skipped, and any clip
    // track_id not named here is appended on top (defensive). Empty = legacy
    // first-seen behaviour.
    void set_track_order(std::vector<std::string> order);

    // Global Effect Track spans (issue 0017). Applied after compositing all
    // tracks: while timeline-time is inside a span, the composited frame is
    // re-processed by that span's effect shader. Empty = no timeline effects.
    void set_effect_spans(std::vector<EffectSpan> spans);
    void set_shared_egl_context(void* display, void* share_context,
                                void* config) noexcept;

    // --- lifecycle ---------------------------------------------------------
    Result<void> open();
    void         close();

    // --- by-time pull tree (ADR-0003) --------------------------------------
    // Synchronous pull (export / future lockstep, and the building block the
    // pumps drive). These forward to the Tracks directly. The returned
    // CachedFrame is the frame to present (its GL 2D texture), or a black marker
    // for a timeline gap. Semantics match VideoTrackSource/VideoTrack: get_frame_at jumps,
    // advance_next streams forward, step_forward / step_backward move by exact
    // neighbour frames. NOT to be used after start_pumps() (the pumps then own
    // the VideoTracks).
    Result<void> get_frame_at(ClockTime timeline_time, CachedFrame& out);
    Result<void> advance_next(CachedFrame& out, bool& reached_eos);
    Result<void> step_forward(CachedFrame& out, bool& reached_eos);
    Result<void> step_backward(CachedFrame& out);

    // --- preview playback: per-track decode-ahead pumps (ADR-0011) ----------
    // Move each opened VideoTrack into a background VideoTrackPump (own decode thread +
    // ready-ring). After this the synchronous methods above must not be used;
    // drive playback with play/pause/seek + sample_composite at a fixed
    // composition rate. Call once, after open().
    Result<void> start_pumps();
    void         play();
    void         pause();
    // Reposition every pump to timeline-time t (also sets the playhead). Pair
    // with wait_pumps_ready() when a frame must be shown synchronously.
    void         seek(ClockTime t);
    bool         wait_pumps_ready(int timeout_ms);
    // The consumer's current playhead — drives each pump's decode-ahead bound.
    void         set_playhead(ClockTime t);
    // Sample every track's pump at timeline-time t (hold-last per track), then
    // composite bottom-up. `out.pts` is stamped at t. all_eos is true only when
    // every pump has decoded through EOS. No decode here — a ring read + GL
    // composite only.
    Result<void> sample_composite(ClockTime t, CachedFrame& out, bool& all_eos);
    [[nodiscard]] bool pumps_active() const noexcept;

    [[nodiscard]] ClockTime duration() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
