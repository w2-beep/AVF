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
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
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
    void seek(ClockTime timeline_t, bool interactive = false);

    // Block until the most recently requested seek's preview frame has landed in
    // the ring (or the timeout elapses / the pump stops). Call right after
    // seek() when a frame must be shown synchronously (present_seek). Returns
    // true if the preview frame is ready.
    bool wait_ready(int timeout_ms);

    // SYNCHRONOUS forward advance on the pump thread (paused frame-stepping on
    // the project composition grid). Decodes forward via the track's sequential
    // primitive (advance_next — the cheap "next frame in presentation order",
    // NOT a random-access seek) until the ring holds a frame at/after `grid_t`,
    // or the track ends. Pair with sample() at `grid_t` (hold-last) to read the
    // composited picture, exactly like playback. Usually decodes one frame.
    // Backward stepping uses seek() instead (a get_frame_at cache hit). Must
    // only be called while the pump is paused (the editor steps only when not
    // playing).
    Result<void> advance_to(ClockTime grid_t);

    // SYNCHRONOUS in-place reconcile on the pump thread (Timeline Reconcile
    // decoder reuse, ADR-0002 Option B). Re-parameterises the wrapped VideoTrack
    // with `clips` WITHOUT reopening decoders (precondition: a pure
    // re-parameterisation of the live set — see VideoTrack::reconcile), then
    // repositions the ring to `landing` so the next composite shows the right
    // frame. Posts the work to the pump thread and blocks until it completes,
    // exactly like prewarm()/advance_to(). Must be called while paused with the
    // pump's CONSUMER quiesced (the Compositor/editor stops sampling first).
    // Returns the VideoTrack::reconcile result so the caller can fall back to a
    // full rebuild when the precondition is violated.
    Result<void> reconcile(std::vector<TrackClip> clips, ClockTime landing);

    // SYNCHRONOUS pre-warm on the pump thread: if the decoder is not already
    // primed for contiguous forward play at `t` (a sparse cache-HIT landing),
    // force-decode keyframe..t plus a lookahead run so a following play()
    // streams forward without walking holes — then return. Blocks the caller
    // until the prime completes (or is a no-op when already primed). Called
    // from Editor::play() BEFORE the audio clock starts, so video is ready to
    // stream the instant the clock anchors (no "freeze then catch-up jump").
    // Must only be called while the pump is paused.
    void prewarm(ClockTime t);

    // --- consumer side (read-only, no decode) ------------------------------
    // The playhead the consumer is at. Drives the pump's decode-ahead bound and
    // ring eviction. Cheap; call every composition tick.
    void set_playhead(ClockTime t) noexcept;

    // Latest ring frame with pts <= t (timeline-time). On underrun (decode fell
    // behind: ring max < t) returns the newest available frame (hold-last). A
    // gap contributes a black CachedFrame. Returns false only before the first
    // frame is ever produced (cold start) — caller should hold its previous
    // composite. `out.pts` is timeline-time.
    //
    // If `bracketed` is non-null it is set true iff t falls strictly inside the
    // decoded ring's covered span (a frame <= t AND a frame > t are both
    // resident). A bracketed sample IS the exact held frame for t at any Speed,
    // so the consumer can treat it as exact without a timeline-distance
    // tolerance — slow-mo frames sit far apart in timeline yet are still exact.
    // Only an unbracketed sample (t at/beyond ring max) is a possible underrun.
    bool sample(ClockTime t, CachedFrame& out, bool* bracketed = nullptr);

    // Read-only, non-blocking lookup against the track's persistent Scrub Cache
    // (ADR-0013, issue 0026). `t` is TIMELINE time; the underlying VideoTrack
    // resolves clip + source-time and returns the nearest Proxy Frame with
    // source-pts <= t (stamped back into timeline-time). False on a gap, on a
    // miss, or before any proxy has been filled. Never touches the decode
    // thread or the preview GL context — safe to call every composition tick.
    // prefer_after selects the Proxy Frame on the trailing side of the drag:
    // false = at-or-before (forward scrub), true = at-or-after (backward scrub),
    // so the proxy→exact convergence nudges with the drag (ADR-0013).
    bool scrub_sample(ClockTime t, bool prefer_after, CachedFrame& out) const;
    // Filmstrip Cache sample at a timeline time (ADR-0044); forwards to the track.
    bool filmstrip_sample(ClockTime t, CachedFrame& out,
                          int64_t* clip_start_ns = nullptr,
                          int64_t* clip_end_ns = nullptr) const;

    // Install a callback fired whenever the pump publishes a new ring frame
    // (post-seek preview decode or playing decode-ahead). Used by the editor's
    // timeline worker to converge a paused-seek picture from proxy to exact
    // (R2 in ADR-0013): when the exact frame lands, the worker re-presents
    // at the current target. The callback runs on the pump thread; it must be
    // cheap (a single condition-variable signal in practice). Pass `nullptr`
    // to clear. Set BEFORE start_pumps — otherwise frames published before
    // the callback is installed are silently dropped (no signal).
    void set_frame_ready_callback(std::function<void()> cb);

    // --- Scrub Cache pass-through (ADR-0013/0014/0015) ---------------------
    // The wrapped VideoTrack's persistent Scrub Cache. The fill itself runs
    // INSIDE the C++ core (a per-track sweep on its own thread, ADR-0014/0015)
    // and never touches the pump's preview GL context — these helpers exist so
    // the editor can read back the resident count and drive the Scrub Window
    // setters without hopping onto the pump thread.
    [[nodiscard]] std::size_t scrub_proxy_count() const;

    // Same threading exception applies to the Scrub Window setters: the
    // underlying VideoTrack synchronizes them (own mutex + CV), so the
    // Compositor / editor can call them directly. No-op until start() has
    // opened the track.
    void set_scrub_center(ClockTime timeline_time);
    void set_scrub_geometry(int64_t dense_span_ns, int64_t dense_interval_ns,
                            int64_t coarse_interval_ns);
    void set_scrub_byte_budget(std::size_t bytes);
    void set_scrub_fill_active(bool active);
    void set_filmstrip_fill_active(bool active);
    void set_coarse_fill_paused(bool paused);

    // ADR-0044: forward the Filmstrip visible timeline range + Ladder rung to the
    // owned VideoTrack's Filmstrip Cache fill. No-op until start() opened it.
    void set_filmstrip_view(ClockTime lo, ClockTime hi, int64_t rung_interval_ns);

    // ADR-0044 addendum: forward a live trim PREVIEW (剪映 跟手) to the owned
    // VideoTrack. No-op on tracks that don't own `clip_id`, so the Compositor
    // broadcasts. See VideoTrack::set_filmstrip_trim.
    void set_filmstrip_trim(const std::string& clip_id, bool active,
                            ClockTime timeline_start, ClockTime source_in,
                            ClockTime source_out, ClockTime still_duration,
                            double speed);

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
