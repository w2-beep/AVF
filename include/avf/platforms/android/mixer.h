// Mixer — root of the editing core's by-time AUDIO pull tree (ADR-0007). The
// audio mirror of Compositor.
//
// Consumers (the audio mix worker for preview, the lockstep loop for export)
// pull the Mixer by time and own the pacing; the Mixer fans out the pull to N
// AudioTracks, each of which maps timeline->source per active clip, runs the
// per-clip resample (libswresample, 48 kHz / stereo / float32), applies the
// clip's gain, and returns canonical blocks. The Mixer then sums those tracks
// into one canonical block and soft-limits the result back into [-1, 1] before
// handing it off (issue 0014).
//
// Tracks are built from set_clips() by grouping on TrackClip::track_id; an
// empty id collapses into the implicit "track-0" so callers that don't care
// about multi-track can pass a flat list and keep behaving as a single track.
// Frame alignment is the Mixer's responsibility: each underlying AudioTrack
// may chunk blocks freely across clip boundaries / gaps, the Mixer buffers any
// excess per-track tail and pulls every track in lock-step (kAudioBlockFrames
// at a time) so summing is straight element-wise.
//
// Like AudioTrackSource the pull methods BLOCK (they drive the codec) and run
// on the audio mix worker, never the UI thread.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <memory>
#include <string>
#include <vector>

#include "avf/core/clock_time.h"
#include "avf/core/result.h"
#include "avf/platforms/android/audio_track.h"
#include "avf/platforms/android/audio_track_source.h"  // AudioBlock
#include "avf/platforms/android/track_clip.h"

namespace avf {
namespace android {

class Mixer {
public:
    explicit Mixer(std::string name);
    ~Mixer();

    Mixer(const Mixer&)            = delete;
    Mixer& operator=(const Mixer&) = delete;

    // Pre-open: declare every clip on every track. Clips with the same
    // track_id are sequenced by the same AudioTrack (must not overlap); clips
    // on different tracks may overlap and are summed. Order doesn't matter —
    // open() groups them and AudioTrack::open() sorts each group by
    // timeline_start. Empty track_id == implicit "track-0".
    void set_clips(std::vector<TrackClip> clips);

    // Select the audio decode backend for every track this Mixer opens
    // (ADR-0047). Call before open(); defaults to Software (libavcodec).
    void set_decode_mode(AudioDecodeMode mode);

    // In-place Timeline Reconcile (ADR-0002 Option B): re-parameterise the live
    // tracks WITHOUT reopening audio decoders — the audio mirror of
    // Compositor::reconcile. Each AudioTrack re-adopts its active source by Clip
    // Identity; only an added clip opens a decoder (lazily). `landing` is the
    // post-edit timeline position the next get_block_at re-anchors to. Fails
    // (caller rebuilds) if the track set changed or a track can't reparam.
    Result<void> reconcile(std::vector<TrackClip> clips, ClockTime landing);

    Result<void> open();
    void         close();

    // By-time pull tree (ADR-0003/0007), in TIMELINE time. Returns one
    // canonical block per call, fixed at kAudioBlockFrames frames except at
    // EOS / on the seek point where the tail may be shorter. A point in time
    // where every track is silent (gap on every track) yields out.silent =
    // true with samples.empty(). reached_eos = true only when ALL tracks have
    // run out of clips.
    Result<void> get_block_at(ClockTime timeline_time, AudioBlock& out);
    Result<void> advance_next(AudioBlock& out, bool& reached_eos);

    // OFFLINE parallel render of the WHOLE timeline into one interleaved f32
    // buffer (kAudioChannels-major), summed across tracks + soft-limited — the
    // export fast path (P1). Each (track,clip) is decoded + time-stretched on a
    // worker thread, then the per-track streams are stitched and summed.
    //
    // Equivalence: per-clip stretch state is self-contained (prime on entry,
    // flush on exit), so a single-clip render reproduces that clip's samples
    // exactly. For back-to-back (contiguous) clips the result is byte-identical
    // to walking advance_next serially; only leading/gap SILENCE may differ by
    // <=1 frame (an artefact of the serial path's own ns<->frame rounding).
    //
    // Does NOT use the open() pullers; safe to call without open(). `max_threads`
    // <= 0 means use hardware_concurrency.
    Result<void> render_parallel(std::vector<float>& mixed, int64_t& total_frames,
                                 int max_threads = 0);

    [[nodiscard]] ClockTime duration() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
