// Render Plan synthesis policy — the pure per-frame "what contributes" decision
// behind the Compositor's FramePlan (ADR-0016).
//
// Given a timeline-time, the static placement of every track's clips, each
// clip's opacity, the Effect Track spans and the Project Resolution, this
// decides — for THIS frame — which tracks contribute, which clip is live on
// each, the clamped opacity, and which (if any) Effect Track span applies per
// track and globally. It is the bug-prone branchy part (black/empty gate, gap /
// past-end gate, zero-opacity gate, span time+scope matching) lifted out of the
// Android Compositor so it is host-testable, free of GL and CachedFrame.
//
// The Android Compositor stays the Adapter: it builds these inputs from its
// pulled frames + PerTrack state, calls synthesise_render_plan, then hydrates a
// FramePlan by attaching the real GL textures / EffectInstances by index. The
// returned per-track gate reasons drive the preview-flicker diagnostic.
#pragma once

#include <string>
#include <vector>

#include "avf/core/clip_transform.h"
#include "avf/core/clock_time.h"
#include "avf/core/placed_clip_map.h"
#include "avf/core/property_curve.h"

namespace avf {

// Why a track was kept or dropped at one frame. Order of evaluation is
// observable (diagnostics): black/empty first, then no-active-clip, then
// zero-opacity. Matches the legacy Compositor gate order exactly.
enum class PlanGate {
    kKept,
    kDroppedNoClip,
    kDroppedBlack,
    kDroppedZeroOpacity,
};

// Which boundary frame the FROZEN partner clip is pinned to during a Transition
// (ADR-0029): the incoming clip's first frame in the lead-in half, the outgoing
// clip's last frame in the lag half.
enum class FreezeEdge {
    kNone = 0,
    kFirstFrame,
    kLastFrame,
};

// One clip's placement + the only authoring field that gates synthesis
// (opacity). Layout / effects are NOT here: they don't affect the decision, so
// the Adapter reads them by index off its own clips once a pick is returned.
struct SynthClip {
    PlacedClipMap placed;          // Speed-aware timeline placement (ADR-0017)

    // Still clip (Freeze, ADR-0032 / Text Clip, ADR-0036): its source-time is
    // CONSTANT across the placed span, so animated curves below are evaluated in
    // clip-relative TIMELINE-time (grid_t - timeline_start) instead of source-
    // time — otherwise a fade/move/scale would freeze on its first Keyframe. An
    // ordinary media clip (false) evaluates curves at source-time so the
    // animation sticks to the content (and mirrors under Reverse).
    bool          is_still = false;

    float         opacity = 1.0f;  // pre-clamp; clamped to [0,1] by synthesis

    // Animated Opacity (ADR-0033). When non-empty, the effective opacity at a
    // frame is this curve evaluated at the clip's source-time (live clip: at
    // grid_t; a frozen Transition partner: at its pinned boundary), and the
    // scalar `opacity` above is the ignored fallback. Empty = use `opacity`.
    PropertyCurve opacity_curve;

    // Static Layout transform fallback + its animated curves (ADR-0033/0034).
    // `transform` carries the scalar scale/translate/rotation; each curve, when
    // non-empty, overrides its channel at the clip's source-time. The resolved
    // transform is returned on TrackPick (geometry is built in the Adapter).
    ClipTransform transform;
    PropertyCurve scale_curve;
    PropertyCurve translate_x_curve;
    PropertyCurve translate_y_curve;
    PropertyCurve rotation_curve;
};

// One track's per-frame synthesis input. `sample_black` is the Adapter's verdict
// on the pulled frame (texture==0 / black / non-positive dims = true).
struct SynthTrack {
    std::string            id;
    std::vector<SynthClip> clips;
    bool                   sample_black = false;
};

// One Effect Track span's timing + Scope (ADR-0010). `target_track_id` empty =
// global (run on the final composite); non-empty = that track's id. The carried
// effect itself stays in the Adapter and is attached by span index.
struct SynthSpan {
    ClockTime   start{0};
    ClockTime   end{0};
    std::string target_track_id;
};

// A Transition at the boundary between two adjacent clips on one track (ADR-0029).
// `after_clip_index` is the OUTGOING clip's index within `tracks[track_index]`;
// the incoming clip is `after_clip_index + 1`. The boundary T0 is derived from
// the outgoing clip's placement end, and the window is [T0 - D/2, T0 + D/2].
// `duration` (D) is assumed already clamped by the authoring layer so the window
// fits both clips and neighbouring transitions don't overlap; synthesis is
// defensive regardless (out-of-clip times fall through the normal gates).
struct SynthTransition {
    int            track_index      = -1;
    int            after_clip_index = -1;
    ClockTime      duration{0};
};

// A kept track's resolved contribution. Indices refer back into the synthesis
// inputs so the Adapter can attach GL textures, layouts and effects.
//
// Transition (ADR-0029/0030): when `transition_index >= 0`, this track is inside a
// Transition window and the field is the index of the responsible transition in the
// synthesis input (so the Adapter resolves its name + params by index — the core is
// identity-agnostic, ADR-0030). `clip_index` is the LIVE clip (sampled at grid_t, as
// usual); `partner_clip_index` is the FROZEN neighbour, pinned to `partner_freeze`'s
// boundary frame. The executor renders both (each opacity-applied) and combines them
// by the resolved transition + `transition_progress` (p ∈ [0,1], 0 at window start,
// 0.5 at the boundary, 1 at window end). When `transition_index < 0` the partner /
// progress fields are unused and behaviour is identical to a plain single clip.
struct TrackPick {
    int   track_index   = -1;  // index into the input tracks
    int   clip_index    = -1;  // LIVE clip within that track
    float opacity       = 1.0f;  // clamped to [0,1]
    int   track_fx_span = -1;  // index into spans, or -1 if none applies

    // Resolved Layout transform for the LIVE clip at this frame (ADR-0033/0034):
    // the static scalars with any animated channel evaluated at grid_t's
    // source-time. The Adapter feeds this to clip_model_matrix.
    ClipTransform transform;

    int        transition_index    = -1;     // index into input transitions, -1 = none
    float      transition_progress = 0.0f;  // p ∈ [0,1]
    int        partner_clip_index  = -1;     // FROZEN neighbour clip, or -1
    float      partner_opacity     = 1.0f;   // clamped to [0,1]
    FreezeEdge partner_freeze      = FreezeEdge::kNone;
    // Resolved transform for the FROZEN partner, evaluated at its pinned boundary
    // source-time (unused when transition_index < 0).
    ClipTransform partner_transform;
};

// The synthesis verdict for one frame.
struct RenderPlanPick {
    int                    out_w = 0;
    int                    out_h = 0;
    std::vector<TrackPick> tracks;          // kept only, input order preserved
    // ALL active global-scope spans (empty target) at grid_t, in span
    // declaration order = stacking z-order (ADR-0046). The executor chains them
    // over the final composite. Was a single first-match int pre-0046.
    std::vector<int>       global_fx_spans;      // indices into spans
    std::vector<PlanGate>  gates;           // index-aligned with input tracks
};

// Decide the frame's plan. out_w/out_h come from resolve_project_resolution(
// proj_w, proj_h) so Preview and Export size the canvas identically. A track is
// kept only when it has a non-black sample, an active clip covering grid_t, and
// clamped opacity > 0; otherwise `gates[i]` records why it dropped.
//
// `transitions` (ADR-0029) may be empty (the common case). When grid_t falls in a
// transition window, the kept TrackPick for that track carries the live + frozen
// partner clips, the responsible transition's index and progress. Gates still key off the LIVE clip's sample,
// so a black live sample drops the whole track exactly as without a transition.
// `frame_dur_ns` (the Composition Rate's frame duration; 0 = no quantisation)
// frame-aligns each clip's START for the activation test so a clip placed at a
// raw, sub-frame playhead (e.g. a Text Clip added while paused) is active from
// the grid frame its start falls in — matching the floor-snapped paused landing
// (ADR-0016). Only the lower activation bound moves; end / source mapping / the
// zero-length (unresolved) rule are unchanged.
[[nodiscard]] RenderPlanPick synthesise_render_plan(
    ClockTime grid_t,
    const std::vector<SynthTrack>&      tracks,
    const std::vector<SynthSpan>&       spans,
    const std::vector<SynthTransition>& transitions,
    int proj_w, int proj_h, int64_t frame_dur_ns = 0);

// One static boundary frame the Compositor must snapshot before realtime use
// (ADR-0029): clip `clip_index` on track `track_index`, its FIRST frame
// (`first == true`, source_in) or LAST frame (`first == false`, source_out).
struct PrewarmTarget {
    int  track_index = -1;
    int  clip_index  = -1;
    bool first       = false;
};

// Decide WHICH boundary frames to prewarm for a set of Transitions — the pure
// half of Compositor::prewarm_transitions, lifted out of the (host-untested)
// Android executor so the choice is testable (ADR-0029, docs/scenarios.md).
//
// For each transition whose window is real (incoming clip exists), two frames
// must be ready before any composite: the incoming clip's FIRST frame (the
// lead-in partner) and the outgoing clip's LAST frame (the lag partner).
// `clip_counts[i]` is the number of clips on track i; a transition with an
// out-of-range track or no successor clip contributes nothing. Targets are
// de-duplicated and returned in a stable order (transition order, incoming
// before outgoing). The executor then just decodes each target and caches it.
[[nodiscard]] std::vector<PrewarmTarget> plan_prewarm_targets(
    const std::vector<SynthTransition>& transitions,
    const std::vector<int>&             clip_counts);

}  // namespace avf
