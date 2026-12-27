// VideoTrack — sequences multiple non-overlapping clips on ONE video track and
// serves the by-time pull tree in TIMELINE time (ADR-0003/0008, issue 0012).
//
// Given a timeline-time T it selects the clip covering T, maps T to that clip's
// source-time (source_in + (T - timeline_start)), pulls that clip's VideoTrackSource
// and returns the frame stamped back in TIMELINE time. Positions that fall
// between clips (gaps) return a black marker (CachedFrame::black). To cross clip
// boundaries without a stall it keeps the next clip's VideoTrackSource prefetched,
// so at most TWO VideoTrackSources (hence ~2 hardware decoders) are open at once.
//
// Same threading contract as VideoTrackSource: the pull methods BLOCK and must
// run on a timeline worker thread, never the UI thread.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "avf/core/clock_time.h"
#include "avf/core/result.h"
#include "avf/platforms/android/track_clip.h"
#include "avf/platforms/android/video_track_source.h"

namespace avf {
namespace android {

class VideoTrack {
public:
    explicit VideoTrack(std::string name);
    ~VideoTrack();

    VideoTrack(const VideoTrack&)            = delete;
    VideoTrack& operator=(const VideoTrack&) = delete;

    // Configuration (call before open()). Clips may be passed in any order;
    // open() sorts them by timeline_start. Caller is responsible for validating
    // non-overlap / source_out presence (Editor::prepare does this).
    void set_clips(std::vector<TrackClip> clips);
    void set_shared_egl_context(void* display, void* share_context,
                                void* config) noexcept;

    Result<void> open();
    void         close();

    // In-place re-parameterisation for Timeline Reconcile decoder reuse
    // (ADR-0002 Option B). Replaces the clip set with `clips` WITHOUT reopening
    // any decoder, on the precondition that `clips` is a pure re-parameterisation
    // of the current set: the same Clip Identities (same id + source_uri),
    // possibly reordered, with only trim / timeline_start / Speed / still /
    // text changed. The currently-active source is kept and re-adopted by id;
    // the prefetched/warm sources are dropped (re-armed lazily). Each clip's
    // PlacedClipMap and the Scrub Cache layout are rebuilt.
    //
    // THREADING: must run on the pump thread (the only thread that touches this
    // VideoTrack) — VideoTrackPump::reconcile posts it there, like seek().
    // Returns an error (leaving the track usable) if the precondition is
    // violated (e.g. the active clip's source no longer matches), so the caller
    // can fall back to a full rebuild.
    Result<void> reconcile(std::vector<TrackClip> clips);

    // By-time pull tree, all in TIMELINE time (ADR-0003). See VideoTrackSource for
    // the per-clip semantics; here a gap yields out.black = true at `pts`.
    // should_abort (optional): forwarded to VideoTrackSource::get_frame_at so an
    // interactive scrub superseded by a newer seek abandons an in-flight full-res
    // decode ("过期即弃"). See VideoTrackSource for the exact semantics.
    Result<void> get_frame_at(ClockTime timeline_time, CachedFrame& out,
                                SeekDecodeMode mode = SeekDecodeMode::kExact,
                                const std::function<bool()>& should_abort = {},
                                const std::function<ClockTime()>& latest_target = {});
    Result<void> get_frame_at(ClockTime timeline_time, CachedFrame& out,
                            bool force_decode,
                            const std::function<bool()>& should_abort = {}) {
            return get_frame_at(timeline_time, out,
                                force_decode ? SeekDecodeMode::kForceWarm
                                             : SeekDecodeMode::kExact,
                                should_abort);
            }
    Result<void> advance_next(CachedFrame& out, bool& reached_eos);
    Result<void> step_forward(CachedFrame& out, bool& reached_eos);
    Result<void> step_backward(CachedFrame& out);

    // True iff a play resume at `timeline_time` would stream forward contiguously
    // WITHOUT a reposition decode. A gap (no clip) is trivially ready (black needs
    // no decode); a resume that crosses into a clip other than the active one is
    // NOT ready (it must (re)activate + decode). Otherwise it defers to
    // core::forward_resume_ready: the active source's demux must be forward-primed
    // (VideoTrackSource::is_forward_primed) AND the resume point must fall inside
    // the decoded run still resident in the caller's ring [ring_min_ns,
    // ring_max_ns] — so a paused-overshoot landing (frontier carried past the
    // pause point but still buffered) resumes without a needless flush. The pump
    // owns the ring and passes its span in. Same worker-thread contract as
    // get_frame_at/advance_next.
    [[nodiscard]] bool forward_resume_ready_at(ClockTime timeline_time,
                                               int64_t ring_min_ns,
                                               int64_t ring_max_ns,
                                               int64_t tolerance_ns) const;

    // Total timeline length: the largest clip timeline-end.
    [[nodiscard]] ClockTime duration() const noexcept;

    // --- Scrub Cache (ADR-0013/0014/0015) ----------------------------------
    // The track owns a persistent Scrub Cache (one GL context + upload thread in
    // the shared EGL group) that survives the active/next VideoTrackSource
    // churn, so the background sweep can pre-fill clips the playhead hasn't
    // reached. The fill itself is a dedicated VideoTrackSource on the track's
    // own thread (ADR-0014); the Scrub Window controls below drive its
    // density and lifecycle (ADR-0015).
    //
    // scrub_sample maps a TIMELINE time to its clip + source-time and returns
    // the nearest resident proxy at/before it, stamped back into timeline-time
    // (the same convention as get_frame_at). Returns false in a gap or on a
    // miss.
    //
    // scrub_proxy_count reports total resident proxies (fill progress / tests).
    bool scrub_sample(ClockTime timeline_time, bool prefer_after,
                      CachedFrame& out) const;
    [[nodiscard]] std::size_t scrub_proxy_count() const;

    // --- Scrub Window setters (ADR-0015) -----------------------------------
    // The Compositor owns the timeline-time Scrub Window state and fans out to
    // each VideoTrack via these setters. The track translates timeline-time into
    // its own Scrub Cache state (eviction center, byte budget) and adapts the
    // background fill density per-frame. All cheap and thread-safe; safe before
    // open() (cached and applied at open) or after.

    // Move the Scrub Window's center to a timeline-time. High-frequency: every
    // user seek and every playhead update during paused-seek convergence. Wakes
    // the fill thread (it re-evaluates which clip to fill).
    void set_scrub_center(ClockTime timeline_time);

    // Replace the Scrub Window's geometry (low frequency: UI zoom level
    // changes, default value re-resolution). dense_span_ns is the half-width of
    // the dense region around center; dense_interval_ns is the proxy interval
    // inside that region; coarse_interval_ns is the proxy interval everywhere
    // else (including past EOT and before t=0). Pass <= 0 to keep a value
    // unchanged. Wakes the fill thread.
    void set_scrub_geometry(int64_t dense_span_ns, int64_t dense_interval_ns,
                            int64_t coarse_interval_ns);

    // Replace the Scrub Cache's byte budget. The cache evicts immediately if
    // the new budget is lower than the resident size. Cheap; thread-safe.
    void set_scrub_byte_budget(std::size_t bytes);

    // Toggle the scrub fill source's lifecycle gate (B-strict, ADR-0015). True on
    // pause / track open while paused; false on play / track close. The scrub fill
    // thread opens its dedicated VideoTrackSource on true and closes it on false,
    // so playback runs with zero scrub fill codecs. Wakes the scrub fill thread.
    void set_scrub_fill_active(bool active);

    // Toggle the Filmstrip fill loop independently of scrub fill (ADR-0015
    // amendment). Defaults true; Compositor::play() leaves this on so timeline
    // thumbnails keep filling during playback. Wakes the film fill thread.
    void set_filmstrip_fill_active(bool active);

    // Temporarily pause the coarse fill (is safety grid) loop so it releases its
    // hardware codec. The paused prepass resumes incrementally when unpaused
    // (resident-skip avoids re-decoding). Used by Compositor::prewarm() to yield
    // codec resources for the play-transition decode.
    void set_coarse_fill_paused(bool paused);

    // --- Timeline Filmstrip (ADR-0044) -------------------------------------
    // The track owns a SECOND Texture Cache Core instance (the Filmstrip Cache)
    // that holds tiny thumbnail textures, filled by the SAME background sweep as
    // the Scrub Cache (no second decoder). The host pushes the currently visible
    // timeline range + the chosen Thumbnail Ladder rung interval; when the sweep
    // is idle and not preempted by a fresh seek (scrub keeps priority), it
    // point-fetches this range into the Filmstrip Cache at the rung cadence.
    // Pass an empty range (hi <= lo) or rung <= 0 to disable Filmstrip fill.
    // Cheap and thread-safe; wakes the fill thread.
    void set_filmstrip_view(ClockTime lo, ClockTime hi, int64_t rung_interval_ns);

    // Trim PREVIEW (剪映 跟手, ADR-0044 addendum). While the host drags a trim
    // handle it streams the live, uncommitted placement for the clip `clip_id`
    // so the Filmstrip band re-tiles to FOLLOW the finger (shrink hides thumbs,
    // extend reveals the newly-exposed source). Overrides ONLY the filmstrip's
    // view of that clip — the pump it plays from is untouched. `active=false`
    // (or any set_clips/reconcile) clears it. A no-op on the tracks that don't
    // own the clip, so the Compositor can broadcast. `still_duration` valid
    // (> 0) selects the Freeze/Image (constant-hold) placement; else a normal
    // [in,out]×speed map. Cheap and thread-safe; wakes the fill thread.
    void set_filmstrip_trim(const std::string& clip_id, bool active,
                            ClockTime timeline_start, ClockTime source_in,
                            ClockTime source_out, ClockTime still_duration,
                            double speed);

    // Sample the Filmstrip Cache at a TIMELINE time (ADR-0044): map T→clip→
    // source-time (as scrub_sample) and return the nearest resident thumbnail
    // at/before (fallback after) as a GL 2D texture in `out` (with a lease that
    // keeps it alive while held). Returns false in a gap or when the covering
    // clip has no resident thumbnail yet. Thread-safe; the Filmstrip render
    // thread calls this while pump/fill threads run.
    // If non-null, `clip_start_ns`/`clip_end_ns` receive the covering clip's
    // timeline span [start, end) so the caller can clamp a display cell to the
    // clip edge (no thumbnail overhang past the clip).
    bool filmstrip_sample(ClockTime timeline_time, CachedFrame& out,
                          int64_t* clip_start_ns = nullptr,
                          int64_t* clip_end_ns = nullptr) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
