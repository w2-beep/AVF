// ScrubCache — one VideoTrack's Scrub Cache of Proxy Frames (ADR-0013).
//
// A temporally sparse store of preview frames (default ~1/second) sampled across
// ALL of a track's clips, drawn by the Compositor as an instant fallback while
// the exact decode catches up during interactive seek. Proxies are keyed by
// (clip_index, source-time), so the time mapping (timeline-time -> clip ->
// source-time) stays in VideoTrack, which owns this cache.
//
// Lifetime: owned by VideoTrack, NOT by VideoTrackSource. A track keeps only the
// active + prefetched VideoTrackSource open at once (they churn as the playhead
// crosses clips), so a per-source cache would be destroyed before the user
// scrubs to a far clip. The track-level cache persists across that churn, which
// is what lets the background worker pre-fill the whole timeline.
//
// Threading / GL (F1): the cache owns its own GL context in the shared EGL group
// and a single dedicated upload thread, so proxy generation never touches the
// preview decode contexts. The primary fill path (ADR-0014) hands in
// already-decoded full-resolution textures via enqueue_proxy_texture(); the
// upload thread FBO-downscales them into small GL_TEXTURE_2D proxies entirely on
// the GPU, visible to the Compositor via the share group. A legacy CPU path
// (enqueue_proxy, RGBA from Android MediaMetadataRetriever) remains for the JNI
// surface but is no longer the fill mechanism.
//
// Eviction (ADR-0015): per-track byte budget, distance-from-timeline-center.
// VideoTrack tells the cache its clip layout once (set_clip_layout) so the cache
// can map (clip_index, src_pts) → timeline-pts and compute |tl_pts − center| as
// the eviction metric. Entries farthest from center retire first; insert order
// is the tiebreaker. The default budget (512MB) is chosen so the default Scrub
// Window (±10s @ 100ms ≈ 400MB at 540×960 RGBA) fits with headroom for the
// coarse layer; short-clip workloads from ADR-0014 fit comfortably and never
// trigger eviction (behaviour-preserving default).
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <cstdint>
#include <memory>

#include "avf/platforms/android/video_track_source.h"  // CachedFrame, TextureLease

namespace avf {
namespace android {

class ScrubCache {
public:
    ScrubCache();
    ~ScrubCache();

    ScrubCache(const ScrubCache&)            = delete;
    ScrubCache& operator=(const ScrubCache&) = delete;

    // Spawn the upload thread, which creates a shared-group GL context from the
    // sink/compositor's EGL handles. Returns false if the context could not be
    // created. Idempotent (a second call while running is a no-op true).
    bool start(void* egl_display, void* egl_share, void* egl_config);

    // Stop the upload thread and delete all proxy textures. Idempotent.
    void stop();

    // Register one already-decoded full-resolution frame (a GL_TEXTURE_2D in the
    // shared EGL group) as the source for a proxy at (clip_index, src_pts_ns).
    // The upload thread FBO-downscales it (long edge -> max_dim) into a small
    // proxy texture entirely on the GPU — no GPU->CPU readback, no CPU upload
    // (ADR-0014). `src_lease` keeps the source texture alive until the downscale
    // runs; the caller MUST call flush() before tearing down the source whose
    // GlFrameCache minted that texture (GlFrameCache teardown deletes textures
    // unconditionally). Thread-safe; under back-pressure the oldest pending item
    // is dropped.
    //
    // `protect` marks this proxy as part of the whole-timeline coarse safety grid
    // (ADR-0015 amendment): protected entries evict only after ALL unprotected
    // (dense) entries, so a fast wide scrub always keeps ≤1 coarse-interval
    // coverage even while the dense window churns. Default false (dense / legacy).
    void enqueue_proxy_texture(int clip_index, int64_t src_pts_ns,
                               std::shared_ptr<TextureLease> src_lease,
                               int32_t src_width, int32_t src_height,
                               int32_t max_dim, bool protect = false);

    // Block until the upload queue is fully drained (all pending uploads /
    // downscales applied and the GPU has observed them). Used by the fill source
    // before close(), so no pending downscale samples a just-deleted source
    // texture. No-op if not started.
    void flush();

    // Nearest resident proxy within clip_index, biased to the trailing side of
    // the drag so the proxy→exact convergence nudges WITH the drag (ADR-0013):
    //   - prefer_after=false (forward scrub): largest pts <= src_pts_ns, falling
    //     back to the smallest pts > src_pts_ns when nothing at/before exists.
    //   - prefer_after=true  (backward scrub): smallest pts >= src_pts_ns,
    //     falling back to the largest pts < src_pts_ns when nothing at/after.
    // The opposite side is always the fallback, so a proxy is returned whenever
    // the clip has any; false only when the clip has none resident. Thread-safe;
    // the returned CachedFrame carries a lease that keeps its texture alive
    // while held even across a concurrent eviction.
    bool lookup_directional(int clip_index, int64_t src_pts_ns, bool prefer_after,
                            CachedFrame& out) const;

    // Convenience wrapper for the forward-scrub policy (prefer_after=false).
    bool lookup_at_or_before(int clip_index, int64_t src_pts_ns,
                             CachedFrame& out) const;

    // Total proxies currently resident across all clips (debug / fill progress).
    [[nodiscard]] size_t count() const;

    // --- ADR-0015 sliding window: clip layout, eviction center, byte budget ---
    // Tell the cache how each clip_index maps onto the timeline so it can
    // compute timeline-pts for any (clip_index, src_pts) and rank entries by
    // |timeline_pts − eviction_center| during eviction. Must be called once
    // after start_pumps() (the VideoTrack knows its clip list by then) and
    // re-issued whenever the clip layout changes. The two vectors are indexed
    // by clip_index; lengths must match. Lengths of 0 disable the layout
    // mapping and entries are evicted purely by insert order (legacy).
    // timeline_starts_ns[i] = clip i's start on the timeline (gaps included).
    // source_ins_ns[i]      = clip i's in-point in source-time.
    // speeds[i]             = clip i's Speed (ADR-0017); source→timeline uses
    //                         (src - in)/speed so the eviction distance metric
    //                         matches VideoTrack's ClipTimeMap under variable
    //                         Speed (exact for uniform Speed; M1 scope).
    void set_clip_layout(const int64_t* timeline_starts_ns,
                         const int64_t* source_ins_ns,
                         const double* speeds,
                         int32_t num_clips);

    // Move the eviction center to a timeline-time. The next eviction pass will
    // evict entries whose |timeline_pts − center_ns| is largest first. Cheap;
    // call freely (every seek / playhead update). Has no immediate effect on
    // resident entries — eviction only runs when the byte budget is exceeded.
    void set_eviction_center(int64_t center_ns);

    // Replace the byte budget. If the new budget is below the current resident
    // size an eviction pass runs immediately, retiring farthest-from-center
    // entries until the budget holds. Default budget: 512 MB per cache.
    void set_byte_budget(std::size_t bytes);

    // Approximate bytes resident across all clips (4 bytes per pixel × proxy
    // w×h, summed). Debug / budget telemetry.
    [[nodiscard]] std::size_t resident_bytes() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// The Timeline Filmstrip (ADR-0044) reuses this exact GPU texture cache as its
// "Texture Cache Core" — same downscale + upload thread + TextureLease LRU keyed
// by (clip_index, pts). It is a SEPARATE instance from the scrub cache, driven by
// a Filmstrip fill/budget/eviction-center policy (whole-clip coverage of the
// visible range at a Thumbnail Ladder rung) instead of the Scrub Window policy.
// The alias documents that intent at Filmstrip call sites; no behaviour differs.
using FilmstripCache = ScrubCache;

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
