// VideoTrackPump — the per-track producer in the preview playback pipeline
// (ADR-0011). It is the video analogue of the audio producer (audio_loop +
// Mixer filling the AudioSink ring): a background thread that continuously
// decodes ONE VideoTrack forward into a bounded, timeline-stamped ready-ring, kept
// ahead of the playhead. The Compositor (consumer) samples the ring read-only
// by timeline-time at a fixed composition rate; it never decodes.
//
// Threading contract (the whole point of this class):
//   - The pump thread is the ONLY thread that ever touches the wrapped VideoTrack,
//     its VideoTrackSources, or their GL contexts. It drives them with the
//     UNCHANGED VideoTrack::advance_next (free-run forward) and VideoTrack::get_frame_at
//     (seek reposition) primitives.
//   - sample() is called from the consumer thread and only does a lock-protected
//     read of the ready-ring (no GL, no decode). The texture handles it returns
//     are GlFrameCache pool textures (valid for ~budget frames); the ring is
//     bounded well under that budget and trails/leads the playhead so the
//     textures it references are never the ones being recycled.
//
// Commands (play/pause/seek/stop) are posted to the pump thread; sample() and
// set_playhead() are lock-free-ish reads/writes of small shared state.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "avf/core/clock_time.h"
#include "avf/core/result.h"
#include "avf/platforms/android/video_track.h"
#include "avf/platforms/android/video_track_source.h"  // CachedFrame

namespace avf {
namespace android {

class VideoTrackPump {
public:
    // Takes ownership of a configured-but-not-yet-open VideoTrack (set_clips +
    // set_shared_egl_context already called). start() opens it on the pump
    // thread so all of the track's GL lives there.
    VideoTrackPump(std::unique_ptr<VideoTrack> track, std::string name);
    ~VideoTrackPump();

    VideoTrackPump(const VideoTrackPump&)            = delete;
    VideoTrackPump& operator=(const VideoTrackPump&) = delete;

    // Spawn the pump thread and open the VideoTrack on it. Blocks until the open
    // result is known. After a successful start the pump is PAUSED at t=0.
    Result<void> start();

    // Join the pump thread and close the VideoTrack.
    void stop();

    // --- commands (async, thread-safe) -------------------------------------
    // Resume free-running decode-ahead from the current ring head.
    void play();
    // Stop decoding; the ring is retained so sample() keeps working.
    void pause();
    // Flush the ring and reposition decoding so the next frames cover `t`. The
    // pump decodes a preview frame at `t` immediately (so a paused seek shows
    // the target frame) and, if playing, resumes forward decode from there.
    void seek(ClockTime timeline_t);

    // Block until the most recently requested seek's preview frame has landed in
    // the ring (or the timeout elapses / the pump stops). Call right after
    // seek() when a frame must be shown synchronously (present_seek). Returns
    // true if the preview frame is ready.
    bool wait_ready(int timeout_ms);

    // --- consumer side (read-only, no decode) ------------------------------
    // The playhead the consumer is at. Drives the pump's decode-ahead bound and
    // ring eviction. Cheap; call every composition tick.
    void set_playhead(ClockTime t) noexcept;

    // Latest ring frame with pts <= t (timeline-time). On underrun (decode fell
    // behind: ring max < t) returns the newest available frame (hold-last). A
    // gap contributes a black CachedFrame. Returns false only before the first
    // frame is ever produced (cold start) — caller should hold its previous
    // composite. `out.pts` is timeline-time.
    bool sample(ClockTime t, CachedFrame& out);

    // True once start() opened the VideoTrack successfully.
    [[nodiscard]] bool open_ok() const noexcept;
    [[nodiscard]] ClockTime duration() const noexcept;
    // True once the pump has decoded through end-of-track at/after the playhead
    // (the consumer uses this to decide global EOS across all pumps).
    [[nodiscard]] bool reached_eos() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
