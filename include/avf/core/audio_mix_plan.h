// AudioMixPlan — the pure, placement-arithmetic core of parallel audio export
// (ADR-0019). Given each (track, clip)'s timeline placement and the number of
// canonical frames it ACTUALLY produced, it computes WHERE each clip's PCM
// lands: the per-track buffer offset, each track's length, the total length,
// and the cross-track summation order — everything the platform needs to stitch
// independently-rendered clip PCM into the final mix without re-deriving
// timeline arithmetic.
//
// Stitch rule (mirrors the serial Mixer / AudioTrack, ADR-0007/0017): within a
// track, clips are ordered by timeline_start; back-to-back clips concatenate
// their PRODUCED frames directly — so a contiguous run is sample-exact w.r.t. a
// serial walk and never re-aligns to the theoretical frame grid — and a real
// gap inserts timeline-derived silence (ns_to_frames(gap)). Tracks are summed
// in track_id order. Pure value logic, no platform/codec deps — host-testable.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "avf/core/placed_clip_map.h"

namespace avf {

// One rendered (track, clip): where it sits on the timeline and how many
// canonical frames its render emitted.
struct AudioMixInput {
    std::string   track_id;             // empty == implicit "track-0"
    PlacedClipMap placed;               // timeline placement (start/end) of the clip
    int64_t       produced_frames = 0;  // frames the render actually emitted
};

// Where one input clip's PCM goes in the assembled mix.
struct AudioMixPlacement {
    int     track_index = 0;  // index into AudioMixPlan::track_lengths
    int64_t dst_frame   = 0;  // offset of this clip's PCM within that track buffer
    int64_t frames      = 0;  // == max(0, input's produced_frames)
};

struct AudioMixPlan {
    // Parallel to the input vector: placements[i] is where clips[i] lands.
    std::vector<AudioMixPlacement> placements;
    // Per-track length in frames, indexed by track_index. The index order is
    // track_id-sorted, which is ALSO the cross-track summation order.
    std::vector<int64_t> track_lengths;
    // Length of the assembled mix = the longest track.
    int64_t total_frames = 0;
};

// Build the assembly plan. `sample_rate` converts gap nanoseconds to silence
// frames. Input order is irrelevant (clips are grouped by track_id and sorted
// by timeline_start internally); the returned `placements` stay parallel to the
// input so the caller can map each rendered PCM block back to its slot.
[[nodiscard]] AudioMixPlan plan_audio_mix(const std::vector<AudioMixInput>& clips,
                                          int sample_rate);

}  // namespace avf
