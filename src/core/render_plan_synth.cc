#include "avf/core/render_plan_synth.h"

#include <algorithm>

#include "avf/core/playback_clock.h"
#include "avf/core/project_resolution.h"

namespace avf {

namespace {

// Frame-quantise a span's START for the activation test, identically to
// active_clip_index (ADR-0016): a span whose start falls inside grid frame k is
// active from k·frame_dur, not from its sub-frame start. Without this an Effect
// Segment dropped at a raw, sub-frame playhead is one frame "early" of the
// committed paused landing (which floors the playhead to the grid) and would not
// show until the playhead is nudged past the next frame boundary. `frame_dur_ns`
// <= 0 (or start == 0) leaves the start untouched.
int64_t frame_snapped_start(ClockTime start, int64_t frame_dur_ns) {
    // The composition grid floor is one primitive (playback_clock::snap_to_grid);
    // timeline starts are >= 0, so this is identical to the old local floor.
    return snap_to_grid(start.nanoseconds(), frame_dur_ns);
}

// First span whose Scope matches `target` and whose [start, end) covers `t`.
// Mirrors the legacy Compositor::Impl::active_effect_span_for: half-open range,
// first match wins. Returns the span index or -1. Start is frame-snapped.
int active_span_index(const std::vector<SynthSpan>& spans, ClockTime t,
                      const std::string& target, int64_t frame_dur_ns) {
    const int64_t tn = t.nanoseconds();
    for (std::size_t i = 0; i < spans.size(); ++i) {
        const SynthSpan& s = spans[i];
        if (s.target_track_id != target) continue;
        const int64_t start = frame_snapped_start(s.start, frame_dur_ns);
        if (tn >= start && tn < s.end.nanoseconds()) return static_cast<int>(i);
    }
    return -1;
}

// ALL spans whose Scope matches `target` and whose [start, end) covers `t`, in
// span declaration order (ADR-0046: global effects stack, declaration = z-order).
// Track-scoped picking stays single (active_span_index); only global stacks.
// Start is frame-snapped (see frame_snapped_start).
std::vector<int> active_span_indices(const std::vector<SynthSpan>& spans,
                                     ClockTime t, const std::string& target,
                                     int64_t frame_dur_ns) {
    const int64_t tn = t.nanoseconds();
    std::vector<int> out;
    for (std::size_t i = 0; i < spans.size(); ++i) {
        const SynthSpan& s = spans[i];
        if (s.target_track_id != target) continue;
        const int64_t start = frame_snapped_start(s.start, frame_dur_ns);
        if (tn >= start && tn < s.end.nanoseconds()) out.push_back(static_cast<int>(i));
    }
    return out;
}

// First clip covering `t` on the track. Mirrors active_clip_at: first
// placed.contains(t) wins; -1 for a gap or past the last clip's end.
//
// `frame_dur_ns` > 0 frame-quantises the clip's START for the activation test:
// a clip whose timeline_start falls inside grid frame k is treated as active
// from the start of frame k (k·frame_dur), not from its sub-frame start. This
// matches the preview==export grid (ADR-0016): a committed paused landing snaps
// the playhead DOWN to the grid (floor), so a clip placed at the raw playhead
// (e.g. a Text Clip added mid-frame) would otherwise be one frame "early" of the
// landing and not show until the next scrub/tick. Only the lower bound moves;
// the end, source mapping and zero-length (unresolved) semantics are unchanged.
int active_clip_index(const SynthTrack& tr, ClockTime t, int64_t frame_dur_ns) {
    const int64_t tn = t.nanoseconds();
    for (std::size_t j = 0; j < tr.clips.size(); ++j) {
        const PlacedClipMap& p = tr.clips[j].placed;
        const int64_t orig_start = p.timeline_start().nanoseconds();
        const int64_t end        = p.timeline_end().nanoseconds();
        if (end <= orig_start) continue;  // unresolved / zero-length: never active
        const int64_t start = snap_to_grid(orig_start, frame_dur_ns);  // grid floor
        if (tn >= start && tn < end) return static_cast<int>(j);
    }
    return -1;
}

float clamp01(float a) {
    if (a < 0.0f) return 0.0f;
    if (a > 1.0f) return 1.0f;
    return a;
}

// Effective (pre-clamp) Opacity of a clip at an absolute source-time (ADR-0033):
// the Opacity Property Curve evaluated there when animated, else the scalar.
float eval_opacity(const SynthClip& sc, ClockTime at_source) {
    return sc.opacity_curve.empty() ? sc.opacity
                                    : sc.opacity_curve.value_at(at_source);
}

// One channel: the curve evaluated at source-time when animated, else the static
// scalar fallback (ADR-0033). Same rule as eval_opacity, for the transform.
float eval_channel(const PropertyCurve& curve, float fallback, ClockTime at) {
    return curve.empty() ? fallback : curve.value_at(at);
}

// Resolved Layout transform of a clip at an absolute source-time: the static
// transform with each animated channel overridden (ADR-0033/0034).
ClipTransform eval_transform(const SynthClip& sc, ClockTime at_source) {
    ClipTransform r;
    r.scale        = eval_channel(sc.scale_curve, sc.transform.scale, at_source);
    r.translate_x  = eval_channel(sc.translate_x_curve, sc.transform.translate_x, at_source);
    r.translate_y  = eval_channel(sc.translate_y_curve, sc.transform.translate_y, at_source);
    r.rotation_deg = eval_channel(sc.rotation_curve, sc.transform.rotation_deg, at_source);
    return r;
}

// The Transition (if any) whose window covers `t` on track `ti` (ADR-0029).
// The window straddles the outgoing clip's placement end: [T0 - D/2, T0 + D/2].
// First match wins; returns the transition's INDEX in `transitions` so the pick
// can carry it (the Adapter resolves name + params by index, ADR-0030), or -1.
int active_transition(
    const std::vector<SynthTransition>& transitions, int ti,
    const SynthTrack& tr, ClockTime t) {
    for (std::size_t k = 0; k < transitions.size(); ++k) {
        const SynthTransition& x = transitions[k];
        if (x.track_index != ti) continue;
        const int after = x.after_clip_index;
        if (after < 0 || after + 1 >= static_cast<int>(tr.clips.size())) continue;
        const int64_t t0 = tr.clips[static_cast<std::size_t>(after)]
                               .placed.timeline_end().nanoseconds();
        const int64_t half = x.duration.nanoseconds() / 2;
        const int64_t tn = t.nanoseconds();
        if (tn >= t0 - half && tn < t0 + half) return static_cast<int>(k);
    }
    return -1;
}

}  // namespace

RenderPlanPick synthesise_render_plan(
    ClockTime grid_t,
    const std::vector<SynthTrack>&      tracks,
    const std::vector<SynthSpan>&       spans,
    const std::vector<SynthTransition>& transitions,
    int proj_w, int proj_h, int64_t frame_dur_ns) {
    RenderPlanPick out;
    const CanvasSize cs = resolve_project_resolution(proj_w, proj_h);
    out.out_w = cs.width;
    out.out_h = cs.height;
    out.gates.assign(tracks.size(), PlanGate::kKept);
    out.tracks.reserve(tracks.size());

    for (std::size_t i = 0; i < tracks.size(); ++i) {
        const SynthTrack& tr = tracks[i];

        // Gate order is observable (matches legacy synthesise_plan): a black /
        // empty sample drops the track even if a clip is active here.
        if (tr.sample_black) {
            out.gates[i] = PlanGate::kDroppedBlack;
            continue;
        }

        const int ci = active_clip_index(tr, grid_t, frame_dur_ns);
        if (ci < 0) {
            // Gap or past the last clip's end: dropping (rather than holding the
            // last frame at fullscreen) keeps a stale frame from masking lower
            // tracks.
            out.gates[i] = PlanGate::kDroppedNoClip;
            continue;
        }

        // Effective Opacity (ADR-0033): an animated clip evaluates its Opacity
        // Property Curve at its evaluation-time; otherwise the scalar is used.
        // For an ordinary clip that is grid_t's source-time (animation sticks to
        // the content); for a STILL clip (Freeze/Text, ADR-0036) source-time is
        // constant, so curves are evaluated in clip-relative TIMELINE-time
        // (grid_t - timeline_start) so the animation plays across the span.
        const SynthClip& live_clip = tr.clips[static_cast<std::size_t>(ci)];
        // For a STILL clip whose start was frame-snapped (above) the landing grid
        // can sit one frame before the raw start, making (grid_t - start) negative;
        // clamp to 0 so an entry animation starts at its first Keyframe rather than
        // a negative source-time.
        const ClockTime live_src =
            live_clip.is_still
                ? ClockTime(std::max<int64_t>(
                      0, (grid_t - live_clip.placed.timeline_start()).nanoseconds()))
                : live_clip.placed.source_at_timeline(grid_t);
        const float a = clamp01(eval_opacity(live_clip, live_src));
        if (a <= 0.0f) {
            out.gates[i] = PlanGate::kDroppedZeroOpacity;
            continue;
        }

        out.gates[i] = PlanGate::kKept;
        TrackPick pick;
        pick.track_index   = static_cast<int>(i);
        pick.clip_index    = ci;
        pick.opacity       = a;
        pick.transform     = eval_transform(live_clip, live_src);
        pick.track_fx_span = active_span_index(spans, grid_t, tr.id, frame_dur_ns);

        // Transition (ADR-0029): if grid_t is inside a transition window, attach
        // the frozen partner clip + progress. The LIVE clip is `ci` (the normal
        // active-clip scan already returns the outgoing clip in the lead-in half
        // and the incoming clip in the lag half, since placements don't overlap).
        if (const int xi =
                active_transition(transitions, static_cast<int>(i), tr, grid_t);
            xi >= 0) {
            const SynthTransition& x = transitions[static_cast<std::size_t>(xi)];
            const int after = x.after_clip_index;
            const int64_t t0 = tr.clips[static_cast<std::size_t>(after)]
                                   .placed.timeline_end().nanoseconds();
            const int64_t d  = x.duration.nanoseconds();
            const bool lead_in = grid_t.nanoseconds() < t0;  // [T0-D/2, T0)
            const int partner  = lead_in ? after + 1 : after;

            pick.transition_index = xi;
            pick.partner_clip_index = partner;
            // The partner is FROZEN on a boundary frame, so its animated Opacity
            // is evaluated at that pinned source-time (ADR-0033): the incoming
            // clip's source_in (lead-in) or the outgoing clip's source_out.
            const SynthClip& partner_clip =
                tr.clips[static_cast<std::size_t>(partner)];
            const ClockTime partner_src = lead_in ? partner_clip.placed.source_in()
                                                  : partner_clip.placed.source_out();
            pick.partner_opacity = clamp01(eval_opacity(partner_clip, partner_src));
            pick.partner_transform = eval_transform(partner_clip, partner_src);
            pick.partner_freeze =
                lead_in ? FreezeEdge::kFirstFrame : FreezeEdge::kLastFrame;
            pick.transition_progress =
                d > 0 ? clamp01(static_cast<float>(grid_t.nanoseconds() -
                                                   (t0 - d / 2)) /
                                static_cast<float>(d))
                      : 0.0f;
        }

        out.tracks.push_back(pick);
    }

    out.global_fx_spans = active_span_indices(spans, grid_t, /*target=*/"", frame_dur_ns);
    return out;
}

std::vector<PrewarmTarget> plan_prewarm_targets(
    const std::vector<SynthTransition>& transitions,
    const std::vector<int>&             clip_counts) {
    std::vector<PrewarmTarget> out;
    out.reserve(transitions.size() * 2);

    const auto already_listed = [&out](int ti, int ci, bool first) {
        for (const auto& t : out) {
            if (t.track_index == ti && t.clip_index == ci && t.first == first) {
                return true;
            }
        }
        return false;
    };
    const auto add = [&](int ti, int ci, bool first) {
        if (!already_listed(ti, ci, first)) {
            out.push_back(PrewarmTarget{ti, ci, first});
        }
    };

    for (const auto& x : transitions) {
        const int ti    = x.track_index;
        const int after = x.after_clip_index;
        if (ti < 0 || ti >= static_cast<int>(clip_counts.size())) continue;
        // Need both the outgoing clip and a real successor (the incoming clip);
        // otherwise the window is degenerate and contributes no frozen frame.
        if (after < 0 || after + 1 >= clip_counts[static_cast<std::size_t>(ti)]) {
            continue;
        }
        add(ti, after + 1, /*first=*/true);   // incoming clip's first frame
        add(ti, after, /*first=*/false);       // outgoing clip's last frame
    }
    return out;
}

}  // namespace avf
