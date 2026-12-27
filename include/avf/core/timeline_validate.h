// Timeline integrity rules — the pure validation behind the editing pull tree
// (ADR-0003 editing-core, ADR-0017 Speed-aware placement).
//
// Before a timeline can be prepared the editor must reject malformed clip sets.
// Two of those rules are pure functions of the clip descriptors — and both are
// correctness-critical (a missed overlap silently double-draws a track; a
// missing source_out makes a multi-clip track ambiguous). They lived inline in
// Editor::build_timeline_inputs, reachable only through the full Android editor.
// Here they are host-testable, and the "track-0" id default is shared with the
// Compositor instead of re-spelled (the ClipTimeMap pattern). Times are ClockTime.
#pragma once

#include <string>
#include <vector>

#include "avf/core/clock_time.h"

namespace avf {

// Normalise a clip/track id: an empty id is the implicit "track-0" so
// single-track callers that never set track_id still share one stable track.
[[nodiscard]] std::string normalize_track_id(const std::string& id);

// One placed clip, as far as timeline-integrity validation is concerned.
struct TimelineClipSpec {
    std::string track_id;
    ClockTime   source_in;
    ClockTime   source_out;      // may be invalid: open-ended "to end of source"
    double      speed = 1.0;
    ClockTime   timeline_start;
    ClockTime   timeline_duration{kClockTimeNone};
    // Still clip stored duration (ADR-0032 Freeze / ADR-0036 Text Clip): when
    // valid (> 0) this clip's timeline duration is exactly this (stored, not
    // derived); source_out/speed are ignored and an absent source_out is allowed
    // even on a multi-clip track.
    ClockTime   still_duration;
    // This clip has NO decodable source — a Text Clip (ADR-0036) or an Image
    // Clip (ADR-0040), whose picture is injected by the Compositor rather than
    // decoded. (A Freeze is NOT injected: it re-decodes a real source.) Such a
    // clip must carry a positive still_duration; see validate_still_clip_invariants.
    bool        injected_still = false;
};

struct TimelineValidation {
    bool        ok = true;
    std::string error;           // human-readable; empty iff ok
};

// Validate a timeline's clips (any order; a copy is sorted internally):
//  (1) every clip on a track that has >1 clip must carry an explicit source_out
//      (an open-ended clip is only allowed as the sole clip on its track),
//  (2) no two clips on the same track may overlap, measured by each clip's
//      derived PlacedClipMap timeline range (Speed-aware, ADR-0017).
// Returns the first violation found.
[[nodiscard]] TimelineValidation validate_timeline_clips(
    std::vector<TimelineClipSpec> clips);

[[nodiscard]] TimelineValidation validate_timeline_grid(
    const std::vector<TimelineClipSpec>& clips, int64_t frame_dur_ns);

// Validate the still-clip invariant: every clip with NO decodable source (a Text
// or Image Clip — `injected_still`) MUST carry a positive still_duration. Such a
// clip rides the freeze / black-placeholder path (the Compositor injects its
// picture) and never opens or seeks a source; without a stored duration the
// VideoTrack would fall through to resolve source_out from a source that was
// never opened — a null-decoder dereference. A Freeze (injected_still == false)
// re-decodes a real source and is exempt. Returns the first violation.
[[nodiscard]] TimelineValidation validate_still_clip_invariants(
    const std::vector<TimelineClipSpec>& clips);

// One authored Transition, as far as integrity validation is concerned
// (ADR-0029). A transition straddles the boundary between two adjacent clips on
// one track: clip `after_clip_index` and the next clip, where the index is into
// that track's clips ordered by timeline_start (the same order the editor and
// VideoTrack sequence them). `duration` is D, the full window width centred on
// the boundary; each half [D/2] reaches into one clip.
struct TimelineTransitionSpec {
    std::string track_id;
    size_t      after_clip_index = 0;
    ClockTime   duration;        // D > 0
};

// Validate authored transitions against the clips they straddle (ADR-0029).
// Assumes `clips` already passed validate_timeline_clips. For every transition:
//  (1) it must name an in-range boundary on a track with >1 clip (after_clip_index
//      and the next clip both exist),
//  (2) the two clips must abut exactly (no gap at the boundary) — a transition
//      cannot blend across black,
//  (3) D > 0,
//  (4) D <= 2*min(durA, durB) — neither half may exceed its clip's length,
//  (5) at most one transition per boundary,
//  (6) where two transitions share a middle clip, the head half it lends to its
//      left transition plus the tail half it lends to its right transition must
//      not exceed the clip's own timeline duration.
// Returns the first violation found.
[[nodiscard]] TimelineValidation validate_timeline_transitions(
    std::vector<TimelineClipSpec> clips,
    std::vector<TimelineTransitionSpec> transitions);

}  // namespace avf
