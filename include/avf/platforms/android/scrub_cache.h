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
// This is Slice 1 of ADR-0013: the cache fills but is not yet consulted by the
// render path. See docs/issues/0025-scrub-cache-background-fill.md.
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

    // Copy one RGBA8888 frame into the upload queue, keyed by (clip_index,
    // source-time). Cheap and thread-safe; the actual GL upload happens on the
    // upload thread. Under back-pressure the oldest still-pending item is dropped.
    //
    // Legacy CPU path (ADR-0013). Superseded by enqueue_proxy_texture (ADR-0014):
    // the GPU fill source produces proxies without ever touching the CPU. Kept
    // only for the Editor::enqueue_scrub_proxy JNI surface; no longer the
    // primary fill path.
    void enqueue_proxy(int clip_index, int64_t src_pts_ns, const uint8_t* rgba,
                       int32_t width, int32_t height);

    // Register one already-decoded full-resolution frame (a GL_TEXTURE_2D in the
    // shared EGL group) as the source for a proxy at (clip_index, src_pts_ns).
    // The upload thread FBO-downscales it (long edge -> max_dim) into a small
    // proxy texture entirely on the GPU — no GPU->CPU readback, no CPU upload
    // (ADR-0014). `src_lease` keeps the source texture alive until the downscale
    // runs; the caller MUST call flush() before tearing down the source whose
    // GlFrameCache minted that texture (GlFrameCache teardown deletes textures
    // unconditionally). Thread-safe; under back-pressure the oldest pending item
    // is dropped.
    void enqueue_proxy_texture(int clip_index, int64_t src_pts_ns,
                               std::shared_ptr<TextureLease> src_lease,
                               int32_t src_width, int32_t src_height,
                               int32_t max_dim);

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

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
