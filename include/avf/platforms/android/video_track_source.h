// VideoTrackSource — a single clip's random-access video provider.
//
// Given a source-time, it yields the decoded frame presented at that time.
// This is the leaf of the editing render core's by-time pull tree: the
// Compositor (and, for a single track, the scrub path directly) calls
// get_frame_at(T) and gets one frame back synchronously. See
//   docs/adr/0002-tracksource-random-access.md
//   docs/adr/0003-editing-core-pull-tree.md
//
// It is NOT a pipeline Element and has no pads on the editing-core side; it is
// pulled by direct method call. Internally it owns a small demux -> decoder
// graph and a GL texture cache.
//
// Decode/cache model (ADR-0002):
//   - Surface-mode MediaCodec decodes into an internal SurfaceTexture.
//   - Each decoded frame is blitted into a VideoTrackSource-owned GL 2D texture and
//     the codec output slot is released immediately (so the ~8-slot pool is
//     never starved).
//   - The cache is a GOP-aligned window keyed by PTS: a miss seeks to the
//     keyframe and decodes the whole GOP into the pool, evicting the previous.
//
// Threading (ADR-0002): get_frame_at BLOCKS (it drives the codec Looper and
// waits). Call it on a timeline worker thread, never the UI thread. Interactive
// scrub coalesces caller-side, single-flight.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "avf/core/clock_time.h"
#include "avf/core/result.h"
#include "avf/core/track_source.h"

namespace avf {
namespace android {

// Defer GL texture deletion to a thread that holds a context in the SAME EGL
// share group (keyed by the shared root EGLContext, i.e. `egl_share`). A
// TextureLease may be released on any thread (sink/pump/compositor dropping a
// CachedFrame), where no GL context is current and — once the producing
// GlFrameCache is gone — no valid context for that texture exists at all. So
// the lease destructor only ENQUEUES the texture id; a GL thread in the group
// (any live GlFrameCache or the Compositor) later drains and glDeleteTextures.
// This makes the texture lifetime lease-owned (RAII) and closes the historic
// "teardown leaked N textures" orphan: the id is freed exactly once, when its
// last reference drops, regardless of which object outlives which.
void gl_reaper_enqueue(void* share_ctx, uint32_t tex) noexcept;
// Delete all textures queued for `share_ctx`. MUST be called with a context in
// that share group current. Safe no-op if the queue is empty.
void gl_reaper_drain(void* share_ctx) noexcept;

// RAII owner of one GL 2D texture. The texture id stays valid until the LAST
// lease referencing it drops (shared_ptr refcount → 0), at which point the
// destructor enqueues it for deferred deletion (see gl_reaper_enqueue). Because
// an id is only ever deleted when no lease holds it, glGenTextures can never
// recycle a still-referenced id — structurally preventing the clip-boundary
// texture-aliasing "black flash".
struct TextureLease {
    uint32_t tex = 0;
    int64_t  pts_ns = 0;
    void*    share_ctx = nullptr;  // share-group key for deferred deletion

    TextureLease() = default;
    TextureLease(uint32_t t, int64_t pts, void* sc = nullptr)
        : tex(t), pts_ns(pts), share_ctx(sc) {}
    ~TextureLease() {
        if (tex && share_ctx) gl_reaper_enqueue(share_ctx, tex);
    }
    TextureLease(const TextureLease&)            = delete;
    TextureLease& operator=(const TextureLease&) = delete;
};

// 缓存帧
struct CachedFrame {
    uint32_t  texture = 0;   // GL 2D 纹理名称（0 == 无效）
    int32_t   width   = 0;   // 宽度
    int32_t   height  = 0;   // 高度
    ClockTime pts{kClockTimeNone};   // 时间戳
    bool      black   = false;
    // Keeps the GL texture alive while this frame is held by a pump ring,
    // compositor hold-last, or sink-facing preview path. `texture` remains the
    // draw handle for existing call sites; this lease is the lifetime owner.
    std::shared_ptr<TextureLease> texture_lease;

    // The static-content sub-rect inside `texture` (ADR-0038, issue 0038). The
    // Compositor fits THIS rect — not the texture's `width × height` — into
    // Layout, so per-glyph TextAnim margin overdraws outside Layout and is
    // clipped only by the canvas. `base_rect_w == 0 || base_rect_h == 0` is
    // the sentinel "treat the full texture as the base rect" — true for
    // decoded video frames and static-text Text Pass output (ADR-0036 §8 cache
    // fast path), so every existing producer collapses to today's behaviour.
    float base_rect_x = 0.0f;
    float base_rect_y = 0.0f;
    float base_rect_w = 0.0f;
    float base_rect_h = 0.0f;
};

class VideoTrackSource {
public:
    explicit VideoTrackSource(std::string name);
    ~VideoTrackSource();

    VideoTrackSource(const VideoTrackSource&)            = delete;
    VideoTrackSource& operator=(const VideoTrackSource&) = delete;

    // --- configuration (call before open()) -------------------------------
    // Mutually exclusive, last one wins (mirrors FfmpegDemux).
    void set_source_url(std::string url);
    void set_source_fd(int fd);

    // The VideoTrackSource caches into GL 2D textures in a context that SHARES with
    // the display sink's EGL context, so cached textures can be drawn by the
    // sink without a copy. Pass the sink's display/context/config (opaque EGL
    // handles as void*). Must be set before open().
    void set_shared_egl_context(void* display, void* share_context,
                                void* config) noexcept;

    // --- lifecycle ---------------------------------------------------------
    // Opens the source, finds the video stream, creates the decoder and the
    // headless GL context. Idempotent failure-safe: on error, leaves the
    // VideoTrackSource closed.
    Result<void> open();
    void         close();

    // --- core primitive (ADR-0002/0003) ------------------------------------
    // Synchronous, blocking. Returns the frame whose presentation interval
    // covers source_time (i.e. the last frame with pts <= source_time). On a
    // cache hit it returns immediately; on a miss it seeks + decodes the GOP.
    // force_decode skips the cache-hit fast path and always seeks+decodes the
    // exact frame at source_time — used to recover from a gappy cache where the
    // cached floor frame is not the true neighbour of source_time (the cache has
    // a hole spanning source_time), which would otherwise serve a stale frame.
    // should_abort (optional): polled during the seek+decode loop on a MISS. When
    // it returns true (e.g. the interactive-scrub caller has been superseded by a
    // newer seek), the decode is abandoned early — the in-flight full-res decode
    // of a position the finger already left is dropped so the decoder is free for
    // the latest target ("过期即弃"). Never interrupts mid-codec-flush; it only
    // stops draining between frames, so it is safe. Ignored on a cache hit.
    Result<void> get_frame_at(ClockTime source_time, CachedFrame& out,
                              SeekDecodeMode mode = SeekDecodeMode::kExact,
                              const std::function<bool()>& should_abort = {},
                              const std::function<ClockTime()>& latest_target = {});
    Result<void> get_frame_at(ClockTime source_time, CachedFrame& out,
                            bool force_decode,
                            const std::function<bool()>& should_abort = {},
                            bool keyframe_only = false) {
        const SeekDecodeMode mode =
            force_decode ? SeekDecodeMode::kForceWarm
            : keyframe_only ? SeekDecodeMode::kKeyframe
                            : SeekDecodeMode::kExact;
        return get_frame_at(source_time, out, mode, should_abort);
    }

    // --- streaming forward playback (ADR-0004) -----------------------------
    // Return the NEXT frame in presentation order, decoding continuously
    // WITHOUT a per-GOP seek. Call repeatedly (e.g. paced to a clock) to play
    // forward: the internal demux free-runs, bounded by back-pressure (the
    // codec is throttled by the consuming cadence, not flushed). On the first
    // call after open() or after a get_frame_at() jump it resumes decoding from
    // the current position — no seek. At end of stream it sets reached_eos=true
    // and leaves `out` empty (texture==0). Same single-flight / worker-thread
    // contract as get_frame_at.
    Result<void> advance_next(CachedFrame& out, bool& reached_eos);

    // --- exact neighbor frame stepping (ADR-0004, issue 0002) --------------
    // Adjacent-frame access relative to the LAST returned frame, by PTS order
    // (frame-rate independent — correct on variable-frame-rate content, since
    // neighbors are real decoded frames, not a fixed time offset).
    //
    // step_forward: the next frame in presentation order. Identical to
    // advance_next (decodes one more frame, or serves read-ahead from cache);
    // sets reached_eos at end of stream.
    //
    // step_backward: the frame immediately PRECEDING the last returned one. A
    // cache hit (no decode, no seek) while that frame is still in the cached
    // GOP window; otherwise it seeks the prior GOP keyframe and decodes forward
    // to it. Stepping back at the start clamps to the first frame. After
    // step_forward then step_backward the cursor returns to the exact same PTS
    // (reversible). Same single-flight / worker-thread contract as get_frame_at.
    Result<void> step_forward(CachedFrame& out, bool& reached_eos);
    Result<void> step_backward(CachedFrame& out);

    [[nodiscard]] ClockTime duration() const noexcept;
    [[nodiscard]] const std::string& name() const noexcept;

    // True iff the decoder is parked for contiguous forward playback WITHOUT a
    // reposition decode: the last positioning was a streaming step or a
    // force/MISS get_frame_at (which leaves the demux parked at the decoded
    // frontier). A cache-HIT get_frame_at leaves the
    // surrounding cache sparse (scrub landing points) and clears this — resuming
    // play from it would walk the holes and jump ahead. This says only "the demux
    // free-runs forward from the decoded frontier"; WHERE that frontier sits
    // relative to a resume point is the pump's call (it owns the decoded ring), so
    // the pump combines this with its ring span via core::forward_resume_ready.
    // Lock-free snapshot; call from the worker thread that drives
    // get_frame_at/advance_next.
    [[nodiscard]] bool is_forward_primed() const noexcept;

    // Returns true iff every cached lease in this source's GL pool has
    // use_count <= 1, i.e. nothing OUTSIDE this source still references one
    // of its textures. VideoTrack uses this as a GC predicate to decide
    // when a retired source is safe to destroy without invalidating a
    // frame still sitting in a downstream pump ring (issue: clip-boundary
    // black flash, ADR-0015 follow-up). Lock-free read; the caller must
    // accept that the answer is a snapshot.
    [[nodiscard]] bool pool_leases_unique() const noexcept;

private:
    // advance_next() body assuming impl_->get_mu is already held by the caller.
    // get_frame_at()'s forward-decode path (ADR-0045) reuses it in a loop to
    // stream forward to a nearby target without releasing the lock.
    Result<void> advance_next_locked(CachedFrame& out, bool& reached_eos);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
