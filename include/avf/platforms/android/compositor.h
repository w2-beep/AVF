// Compositor — root of the editing core's by-time video pull tree (ADR-0003).
//
// Consumers (the timeline worker for preview, the lockstep loop for export)
// pull the Compositor by time and own the pacing; the Compositor maps
// timeline-time -> source-time per active track, fans out to the per-clip
// TrackSources, and blends them in z-order into one output frame.
//
// Rollout (ADR-0008):
//   - issue 0011 (this slice): SINGLE track / SINGLE clip — the Compositor is a
//     pass-through over one TrackSource (no blend yet). It exists so the root
//     abstraction is in place before multi-clip / multi-track land.
//   - issue 0012: a Track sequences multiple clips (clip activation budget).
//   - issue 0013: fan out to N tracks, z-order "over" + per-clip opacity.
//
// Like TrackSource, the pull methods BLOCK (they drive the codec) and must be
// called on a timeline worker thread, never the UI thread.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <memory>
#include <string>

#include "avf/core/clock_time.h"
#include "avf/core/result.h"
#include "avf/platforms/android/track_source.h"

namespace avf {
namespace android {

class Compositor {
public:
    explicit Compositor(std::string name);
    ~Compositor();

    Compositor(const Compositor&)            = delete;
    Compositor& operator=(const Compositor&) = delete;

    // --- configuration (single-track slice; call before open()) ------------
    // The one clip's video source and the shared EGL context (the display
    // sink's), so cached/blitted textures present without a copy. Multi-clip
    // configuration (a Track of clips) arrives in issue 0012.
    void set_source_url(std::string url);
    void set_shared_egl_context(void* display, void* share_context,
                                void* config) noexcept;

    // --- lifecycle ---------------------------------------------------------
    Result<void> open();
    void         close();

    // --- by-time pull tree (ADR-0003) --------------------------------------
    // Single-track slice: these forward to the one TrackSource. The returned
    // CachedFrame is the frame to present (its GL 2D texture). Semantics match
    // TrackSource: get_frame_at jumps, advance_next streams forward,
    // step_forward / step_backward move by exact neighbour frames.
    Result<void> get_frame_at(ClockTime timeline_time, CachedFrame& out);
    Result<void> advance_next(CachedFrame& out, bool& reached_eos);
    Result<void> step_forward(CachedFrame& out, bool& reached_eos);
    Result<void> step_backward(CachedFrame& out);

    [[nodiscard]] ClockTime duration() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
