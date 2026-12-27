#include "avf/core/timeline_validate.h"

#include <algorithm>
#include <map>

#include "avf/core/placed_clip_map.h"

namespace avf {

std::string normalize_track_id(const std::string& id) {
    return id.empty() ? std::string("track-0") : id;
}

namespace {

// A still clip (ADR-0032 Freeze / ADR-0036 Text Clip) is recognised by a valid
// stored duration.
bool is_still(const TimelineClipSpec& c) {
    return c.still_duration.is_valid() && c.still_duration.nanoseconds() > 0;
}

// The clip's placed timeline map — constant stored-duration form for a still
// clip (Freeze or Text), else the ordinary Speed-derived placement (ADR-0017).
PlacedClipMap placed_of(const TimelineClipSpec& c) {
    if (is_still(c)) {
        const ClockTime still = c.timeline_duration.is_valid()
                                ? c.timeline_duration
                                : c.still_duration;
        return PlacedClipMap::freeze(c.source_in, still, c.timeline_start);
    }
    return PlacedClipMap(c.source_in, c.source_out, c.speed, c.timeline_start,
                         c.timeline_duration);
}

}  // namespace

TimelineValidation validate_still_clip_invariants(
    const std::vector<TimelineClipSpec>& clips) {
    for (const auto& c : clips) {
        // Text / Image clips have no decodable source; their picture is injected
        // by the Compositor. They MUST carry a positive still_duration so the
        // VideoTrack rides the freeze/black path instead of trying to resolve a
        // source_out from a decoder that was never opened (a null deref).
        if (c.injected_still && !is_still(c)) {
            return {false,
                    "text/image clip (no decodable source) requires a positive "
                    "still_duration"};
        }
    }
    return {true, {}};
}

TimelineValidation validate_timeline_clips(std::vector<TimelineClipSpec> clips) {
    std::sort(clips.begin(), clips.end(),
              [](const TimelineClipSpec& a, const TimelineClipSpec& b) {
                  if (a.track_id != b.track_id) return a.track_id < b.track_id;
                  return a.timeline_start < b.timeline_start;
              });

    std::map<std::string, size_t> per_track_count;
    for (const auto& c : clips) ++per_track_count[c.track_id];
    for (const auto& c : clips) {
        // A still clip's extent is its stored duration, so it is well-defined
        // with no source_out even on a multi-clip track (ADR-0032 / ADR-0036).
        if (!c.source_out.is_valid() && !is_still(c) &&
            per_track_count[c.track_id] > 1) {
            return {false,
                    "multi-clip track requires explicit source_out on every clip"};
        }
    }

    for (size_t i = 0; i + 1 < clips.size(); ++i) {
        if (clips[i].track_id != clips[i + 1].track_id) continue;
        if (!clips[i].source_out.is_valid() && !is_still(clips[i])) {
            continue;  // open-ended tail clip; harmless
        }
        // Overlap is checked against the DERIVED timeline length under Speed
        // (ADR-0017) — or the stored still-clip duration (ADR-0032/0036). The single
        // source of truth is the clip's PlacedClipMap, the same value the
        // tracks/Compositor build.
        const PlacedClipMap placed_i = placed_of(clips[i]);
        if (placed_i.timeline_end() > clips[i + 1].timeline_start) {
            return {false, "clips on one track must not overlap"};
        }
    }

    return {true, {}};
}

TimelineValidation validate_timeline_grid(
    const std::vector<TimelineClipSpec>& clips, int64_t frame_dur_ns) {
    if (frame_dur_ns <= 0) return {true, {}};
    for (const auto& c : clips) {
        const int64_t start = c.timeline_start.nanoseconds();
        if (start < 0 || start % frame_dur_ns != 0) {
            return {false, "clip timeline_start is not on the composition grid"};
        }
        if (c.timeline_duration.is_valid() &&
            (c.timeline_duration.nanoseconds() <= 0 ||
             c.timeline_duration.nanoseconds() % frame_dur_ns != 0)) {
            return {false,
                "clip timeline_duration is not a whole number of frames"};
        }
    }
    return {true, {}};
}

TimelineValidation validate_timeline_transitions(
    std::vector<TimelineClipSpec> clips,
    std::vector<TimelineTransitionSpec> transitions) {
    // Order clips exactly as validate_timeline_clips / the tracks do, so an
    // authored after_clip_index addresses the same boundary everywhere.
    std::sort(clips.begin(), clips.end(),
              [](const TimelineClipSpec& a, const TimelineClipSpec& b) {
                  if (a.track_id != b.track_id) return a.track_id < b.track_id;
                  return a.timeline_start < b.timeline_start;
              });

    // Per track: the ordered PlacedClipMaps (the single source of truth for
    // each clip's timeline placement + duration under Speed, ADR-0017).
    std::map<std::string, std::vector<PlacedClipMap>> by_track;
    for (const auto& c : clips) {
        by_track[normalize_track_id(c.track_id)].push_back(placed_of(c));
    }

    // Half-window each clip lends to a transition on each side, in ns; used for
    // rule (6) — a middle clip cannot give more than it has.
    std::map<std::string, std::vector<int64_t>> head_lent;  // to the left boundary
    std::map<std::string, std::vector<int64_t>> tail_lent;  // to the right boundary
    std::map<std::string, std::vector<bool>>    boundary_used;

    for (const auto& t : transitions) {
        const std::string tid = normalize_track_id(t.track_id);
        auto it = by_track.find(tid);
        if (it == by_track.end()) {
            return {false, "transition references an unknown track"};
        }
        const auto& placed = it->second;
        const size_t n = placed.size();
        if (t.after_clip_index + 1 >= n) {
            return {false, "transition boundary is out of range"};
        }
        const size_t a = t.after_clip_index;
        const size_t b = a + 1;

        if (placed[a].timeline_end() != placed[b].timeline_start()) {
            return {false, "transition requires the two clips to abut"};
        }
        if (t.duration.nanoseconds() <= 0) {
            return {false, "transition duration must be positive"};
        }

        const int64_t dur_a = placed[a].duration().nanoseconds();
        const int64_t dur_b = placed[b].duration().nanoseconds();
        const int64_t d     = t.duration.nanoseconds();
        const int64_t half  = d / 2;
        if (d > 2 * std::min(dur_a, dur_b)) {
            return {false,
                    "transition duration exceeds twice the shorter clip"};
        }

        auto& used = boundary_used[tid];
        if (used.empty()) used.assign(n, false);
        if (used[a]) {
            return {false, "more than one transition on the same boundary"};
        }
        used[a] = true;

        // Lead-in half eats clip a's tail; lag half eats clip b's head.
        auto& tail = tail_lent[tid];
        auto& head = head_lent[tid];
        if (tail.empty()) tail.assign(n, 0);
        if (head.empty()) head.assign(n, 0);
        tail[a] += half;
        head[b] += half;
    }

    // Rule (6): a clip shared by two transitions must outlast both halves.
    for (const auto& [tid, placed] : by_track) {
        auto tit = tail_lent.find(tid);
        auto hit = head_lent.find(tid);
        for (size_t i = 0; i < placed.size(); ++i) {
            const int64_t lent =
                (hit != head_lent.end() ? hit->second[i] : 0) +
                (tit != tail_lent.end() ? tit->second[i] : 0);
            if (lent > placed[i].duration().nanoseconds()) {
                return {false,
                        "adjacent transitions overrun a shared clip"};
            }
        }
    }

    return {true, {}};
}

}  // namespace avf
