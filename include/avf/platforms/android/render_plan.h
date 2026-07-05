// RenderPlan — the Compositor's per-frame intermediate representation
// (ADR-0016 / CONTEXT.md "Render Plan").
//
// A FramePlan describes how to draw ONE frame at a given timeline-time on the
// project canvas. It is synthesised from current timeline state by
// Compositor::Impl::synthesise_plan, then handed to
// Compositor::Impl::execute_plan which dispatches GL passes.
//
// Pure data: no GL handles to allocate, no threads. The CachedFrames embedded
// in ClipRenderItem hold their own texture_lease, so the plan keeps every
// referenced GL texture alive for as long as it lives.
//
// This is Compositor-internal and never crosses into AVF's push-based Pipeline
// framework — see ADR-0016 "Stays inside the Compositor".
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <string>
#include <vector>

#include "avf/api/editor.h"  // EffectInstance
#include "avf/core/clip_transform.h"  // ClipTransform (ADR-0034)
#include "avf/core/clock_time.h"
#include "avf/platforms/android/video_track_source.h"  // CachedFrame

namespace avf {
namespace android {

// A clip's destination rectangle on the project canvas, normalised to [0..1]
// with UI top-left origin (y-down). See CONTEXT.md "Layout".
//
// {0,0,1,1} (the default) means "fill the whole canvas". The synthesiser
// pulls these from TrackClip::dst_{x,y,w,h}; the executor consumes them as
// glViewport sub-rectangles.
struct DstRect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 1.0f;
    float h = 1.0f;
};

// An Effect Instance placed by an Effect Segment (ADR-0046), carrying the span's
// timeline start so the executor can inject u_time = grid_t - span_start (seconds)
// into time-driven effect passes — the analogue of a Transition's u_progress.
// Clip Effects use the plain EffectInstance path (implicit u_time = 0), since a
// Clip Effect has no span; only Effect Segments animate on span-relative time.
struct SpanEffect {
    EffectInstance effect;
    ClockTime      span_start{};
};

// One contributing clip in a TrackRenderItem.
//
// During a Transition a track has 2+ ClipRenderItems on the same frame;
// otherwise (the common case) exactly 1. A clip in a gap or on a paused
// inactive track produces NO ClipRenderItem — the synthesiser simply omits
// it from the plan, rather than emitting a "black ClipRenderItem".
//
// Decoded source frames are pulled at synthesise time; the executor only
// runs GL passes against `source.texture`.
struct ClipRenderItem {
    CachedFrame                  source;       // already-decoded frame at T
    std::vector<EffectInstance>  effects;      // Clip Effects, run BEFORE layout
    DstRect                      layout;       // normalised to project resolution
    float                        opacity = 1.0f;
    // Layout transform resolved for this frame (ADR-0033/0034): scale / translate
    // / rotation on top of `layout`. Identity by default. The executor composes
    // it with `layout` + source dims into a model matrix (clip_model_matrix).
    ClipTransform                transform;
};

// One Track's contribution to a FramePlan.
//
// `clips` is normally size 1. It is exactly 2 inside a Transition window
// (ADR-0029): the outgoing + incoming clip, one playing real frames and the
// other pinned to a frozen boundary frame (first/last) per which half of the
// window the frame is in. The executor renders each clip into a track-scoped
// FBO, blends them by the transition kind + a scalar progress p∈[0,1] computed
// in core (`render_plan_synth`), then runs `track_fx` on the unified output.
//
// `track_fx` are Effect Track spans with `target_track_id == this->track_id`,
// applied to the track's UNIFIED output (after all clips are rendered),
// BEFORE the track is composited with other tracks. See ADR-0010.
//
// `in_transition` / `transition` / `transition_progress` (ADR-0029/0030):
// `in_transition` is false for the common single-clip case. When true, `clips`
// holds exactly 2 items ordered [outgoing, incoming] (index 0 is the OUTGOING
// clip, index 1 the INCOMING clip), one carrying a real frame and the other its
// frozen boundary frame. `transition` is the resolved Transition Instance (the
// Definition name + params); the executor renders each side to its own canvas
// texture and combines them through that definition's two-sampler shader by
// `transition_progress` (p∈[0,1], 0 = fully outgoing, 1 = fully incoming) into
// the track's unified output before track_fx and compositing.
struct TrackRenderItem {
    std::string                  track_id;
    std::vector<ClipRenderItem>  clips;
    std::vector<SpanEffect>      track_fx;
    bool                         in_transition = false;
    TransitionInstance           transition;            // resolved name + params
    float                        transition_progress = 0.0f;
};

// The per-frame IR. Bottom-up: synthesise → execute.
//
// `out_w` / `out_h` are the project resolution (CONTEXT.md "Project
// Resolution"). Both Preview and Export render at these dimensions; Export's
// encoder may then resample to a different file size, but every Layout and
// Effect geometry inside this plan is evaluated at out_w × out_h, so Preview
// and Export are pixel-identical.
//
// `tracks` is in z-order (index 0 = bottom-most, back() = top-most).
// `global_fx` are Effect Track spans with `target_track_id == ""`, applied to
// the composited frame AFTER all tracks have been blended.
struct FramePlan {
    int                          out_w   = 0;
    int                          out_h   = 0;
    ClockTime                    grid_t{};
    std::vector<TrackRenderItem> tracks;
    std::vector<SpanEffect>      global_fx;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
