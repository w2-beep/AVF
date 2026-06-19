#include "avf/core/audio_mix_plan.h"

#include <algorithm>
#include <map>

namespace avf {
namespace {

inline int64_t ns_to_frames(int64_t ns, int sample_rate) {
    return ns * static_cast<int64_t>(sample_rate) / 1'000'000'000LL;
}

}  // namespace

AudioMixPlan plan_audio_mix(const std::vector<AudioMixInput>& clips, int sample_rate) {
    AudioMixPlan plan;
    plan.placements.resize(clips.size());
    if (clips.empty()) return plan;

    // Group input indices by track_id. std::map keeps tracks in sorted track_id
    // order, which is the cross-track summation order (and matches the Mixer).
    std::map<std::string, std::vector<size_t>> by_track;
    for (size_t i = 0; i < clips.size(); ++i) {
        by_track[clips[i].track_id].push_back(i);
    }

    plan.track_lengths.reserve(by_track.size());
    int track_index = 0;
    for (auto& [tid, idxs] : by_track) {
        (void)tid;
        // Order this track's clips by timeline_start.
        std::sort(idxs.begin(), idxs.end(), [&](size_t a, size_t b) {
            return clips[a].placed.timeline_start().nanoseconds() <
                   clips[b].placed.timeline_start().nanoseconds();
        });

        int64_t prev_te_ns = 0;  // previous clip's timeline_end (0 before the first)
        int64_t dst        = 0;  // running offset within this track's buffer, in frames
        for (size_t i : idxs) {
            const auto&   c      = clips[i];
            const int64_t ts_ns  = c.placed.timeline_start().nanoseconds();
            // Leading/gap silence: only a real gap (next clip starts after the
            // previous one ends) inserts frames; a contiguous clip concatenates
            // directly. Overlap (shouldn't happen on one track) inserts nothing.
            const int64_t sil_ns = ts_ns - prev_te_ns;
            if (sil_ns > 0) {
                const int64_t sf = ns_to_frames(sil_ns, sample_rate);
                if (sf > 0) dst += sf;
            }
            const int64_t frames = c.produced_frames > 0 ? c.produced_frames : 0;
            plan.placements[i]   = AudioMixPlacement{track_index, dst, frames};
            dst += frames;
            prev_te_ns = c.placed.timeline_end().nanoseconds();
        }

        plan.track_lengths.push_back(dst);
        plan.total_frames = std::max(plan.total_frames, dst);
        ++track_index;
    }

    return plan;
}

}  // namespace avf
