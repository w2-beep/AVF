// AudioTrack — sequences multiple non-overlapping clips on ONE audio track and
// serves the by-time AUDIO pull tree in TIMELINE time. The audio mirror of
// Track (ADR-0003/0007/0008, issue 0012/0014).
//
// Given the running timeline cursor it selects the clip covering it, maps
// timeline->source time, pulls that clip's AudioTrackSource and returns the
// canonical block stamped back in TIMELINE time. Positions between clips (gaps)
// return SILENT blocks spanning the gap (the audio analog of VideoTrack's black
// frames). It keeps the next clip's AudioTrackSource prefetched so at most TWO
// are open at once (same bounded ≤2 activation budget as video, ADR-0007/0008).
//
// Reuses TrackClip (track_clip.h) for the clip model. Same threading contract as
// AudioTrackSource: the pull methods BLOCK and run on the audio mix worker.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <memory>
#include <string>
#include <vector>

#include "avf/core/clock_time.h"
#include "avf/core/placed_clip_map.h"
#include "avf/core/result.h"
#include "avf/platforms/android/audio_track_source.h"
#include "avf/platforms/android/track_clip.h"

namespace avf {
namespace android {

class AudioTrack {
public:
    explicit AudioTrack(std::string name);
    ~AudioTrack();

    AudioTrack(const AudioTrack&)            = delete;
    AudioTrack& operator=(const AudioTrack&) = delete;

    // Audio decode backend for every source this track opens (ADR-0047).
    // Call before open(); defaults to Software.
    void set_decode_mode(AudioDecodeMode mode);

    // Clips may be passed in any order; open() sorts by timeline_start. The
    // caller validates non-overlap / source_out presence (Editor::prepare).
    void set_clips(std::vector<TrackClip> clips);

    // In-place Timeline Reconcile (ADR-0002 Option B): re-parameterise this
    // track's clip set WITHOUT reopening the streaming (active) decoder. The
    // active clip is re-adopted by Clip Identity (id); its AudioTrackSource stays
    // open across the swap (no avformat re-open → no audible gap). Fails (caller
    // rebuilds) iff the active clip vanished or its source changed. The caller
    // (Mixer) must reposition the puller to the landing time afterwards.
    Result<void> reconcile(std::vector<TrackClip> clips);

    Result<void> open();
    void         close();

    // By-time pull tree, all in TIMELINE time (ADR-0003). A gap yields
    // out.silent = true with out.frames > 0 at the cursor.
    Result<void> get_block_at(ClockTime timeline_time, AudioBlock& out);
    Result<void> advance_next(AudioBlock& out, bool& reached_eos);

    // Total timeline length: the largest clip timeline-end.
    [[nodiscard]] ClockTime duration() const noexcept;

    // Number of clips, and the RESOLVED timeline placement of clip `i` (clips
    // sorted by timeline_start). Valid only after open(): this is the same
    // PlacedClipMap open() builds once source_out is resolved, so parallel/offline
    // consumers reuse the resolved placement instead of re-deriving it from raw
    // TrackClip fields (whose source_out may still be unresolved). `i` is clamped.
    [[nodiscard]] size_t        clip_count() const noexcept;
    [[nodiscard]] PlacedClipMap clip_placement(size_t i) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
