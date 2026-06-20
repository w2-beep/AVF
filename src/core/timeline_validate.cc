#include "avf/core/timeline_validate.h"

#include <algorithm>
#include <map>

#include "avf/core/placed_clip_map.h"

namespace avf {

std::string normalize_track_id(const std::string& id) {
    return id.empty() ? std::string("track-0") : id;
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
        if (!c.source_out.is_valid() && per_track_count[c.track_id] > 1) {
            return {false,
                    "multi-clip track requires explicit source_out on every clip"};
        }
    }

    for (size_t i = 0; i + 1 < clips.size(); ++i) {
        if (clips[i].track_id != clips[i + 1].track_id) continue;
        if (!clips[i].source_out.is_valid()) continue;  // tail clip; harmless
        // Overlap is checked against the DERIVED timeline length under Speed
        // (ADR-0017), not the raw trim — the single source of truth is the
        // clip's PlacedClipMap, the same value the tracks/Compositor build.
        const PlacedClipMap placed_i(clips[i].source_in, clips[i].source_out,
                                     clips[i].speed, clips[i].timeline_start);
        if (placed_i.timeline_end() > clips[i + 1].timeline_start) {
            return {false, "clips on one track must not overlap"};
        }
    }

    return {true, {}};
}

}  // namespace avf
