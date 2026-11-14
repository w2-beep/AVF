#include "avf/platforms/android/video_track_source.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <android/surface_texture.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "avf/platforms/android/android_video_frame_meta.h"

#include "avf/core/caps.h"
#include "avf/core/element.h"
#include "avf/core/event.h"
#include "avf/core/frame_pool_policy.h"
#include "avf/core/logger.h"
#include "avf/core/pad.h"
#include "avf/core/pipeline.h"
#include "avf/core/structure.h"
#include "avf/core/track_source.h"
#include "avf/platforms/android/android_jvm.h"
#include "avf/platforms/android/android_video_decoder.h"
#include "avf/platforms/android/gl_surface_texture.h"
#include "avf/platforms/android/gl_util.h"  // shared GL primitives (issue 0023)
#include "avf/platforms/ffmpeg/ffmpeg_demux.h"

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::VideoTrackSource";

// Default GOP Cache budget in *bytes* (ADR-0045). The cache holds MULTIPLE
// keyframe-groups (GOP prefixes) so back-and-forth A/B scrub re-hits instead of
// re-decoding a just-resident GOP (superseding ADR-0002's single-GOP window).
// A full-res 1080p RGBA frame is ~8MB, so 512MB holds roughly 2 typical GOPs;
// large enough that an A/B pair both stay resident, tunable via set_byte_budget.
// The per-source byte budget is the interim bound until the global texture
// allocator (ADR-0013/0015/0045 open question) lands.
constexpr size_t kDefaultByteBudget = 512ull << 20;  // 512MB

// Forward-decode-vs-seek knobs (ADR-0045 / issue 0043). On a cache miss that is
// a short forward hop from the streaming cursor, decode forward (no flush/seek)
// instead of a keyframe seek: cheaper when the cursor already sits past/near the
// target's keyframe. kMaxForwardFrames is the hard interaction cap (never spin
// the whole timeline forward); kFlushEquivNs is the flush+seek fixed overhead in
// wall-clock, converted to a frame count against the source cadence to compare
// costs. Interim values — tune on-device (ADR-0045 open question).
constexpr int64_t kMaxForwardFrames = 60;          // ~2s@30fps / 1s@60fps
constexpr int64_t kFlushEquivNs     = 50'000'000;  // ~50ms flush+seek overhead

// Read-ahead contiguity gap (ADR-0045): the "adjacent frame vs decode hole"
// bound. Definition lives in core::contiguity_gap_ns(frame_dur) — both the HIT
// gate and the forward read-ahead below read it, so the derivation is written
// once (not respelled per call site).

// --- blit shaders (OES external -> 2D, mirrors the GL sink's pass 0) -------
constexpr const char* kVertexShader = R"(#version 300 es
in vec2 a_pos;
in vec2 a_uv;
out vec2 v_uv;
uniform mat4 u_xform;
void main() {
    gl_Position = vec4(a_pos, 0.0, 1.0);
    vec4 t = u_xform * vec4(a_uv, 0.0, 1.0);
    v_uv = t.xy;
}
)";

constexpr const char* kFragOES = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform samplerExternalOES u_tex;
void main() { frag = texture(u_tex, v_uv); }
)";

// --- Deferred GL texture reaper (lease-owned texture lifetime) --------------
//
// Per EGL share group (keyed by the shared root EGLContext) queue of texture
// ids whose last TextureLease has dropped. Enqueue is lock-only and callable
// from any thread; drain runs glDeleteTextures and MUST be called with a
// context in that group current. See video_track_source.h for the rationale.
class GlTextureReaper {
public:
    static GlTextureReaper& instance() {
        static GlTextureReaper r;
        return r;
    }
    void enqueue(void* share_ctx, uint32_t tex) noexcept {
        if (!share_ctx || !tex) return;
        std::lock_guard<std::mutex> lk(mu_);
        groups_[share_ctx].push_back(tex);
    }
    void drain(void* share_ctx) noexcept {
        if (!share_ctx) return;
        std::vector<uint32_t> dead;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = groups_.find(share_ctx);
            if (it == groups_.end() || it->second.empty()) return;
            dead.swap(it->second);
        }
        for (uint32_t tex : dead) glDeleteTextures(1, &tex);
    }

private:
    std::mutex mu_;
    std::unordered_map<void*, std::vector<uint32_t>> groups_;
};

}  // namespace

void gl_reaper_enqueue(void* share_ctx, uint32_t tex) noexcept {
    GlTextureReaper::instance().enqueue(share_ctx, tex);
}
void gl_reaper_drain(void* share_ctx) noexcept {
    GlTextureReaper::instance().drain(share_ctx);
}

namespace {

class GlFrameCache {
    struct Entry {
        std::shared_ptr<TextureLease> lease;
        int64_t  pts_ns = INT64_MIN;
        // The keyframe pts of the GOP this frame belongs to (its eviction group,
        // ADR-0045). Set from current_group_id_ at acquire time.
        int64_t  group_id = INT64_MIN;
    };

public:
    ~GlFrameCache() { teardown(); }

    bool init(void* share_display, void* share_context, void* /*share_config*/,
              int32_t width, int32_t height, size_t byte_budget) {
        width_  = width;
        height_ = height;
        byte_budget_ = byte_budget ? byte_budget : kDefaultByteBudget;
        // Uniform per-frame cost: full-res RGBA. Guard against a zero before caps.
        frame_bytes_ = static_cast<size_t>(width > 0 ? width : 1) *
                       static_cast<size_t>(height > 0 ? height : 1) * 4u;
        // Share-group key for the deferred texture reaper: every texture this
        // cache owns is freed via this group so it survives the cache's own
        // teardown (drained by any live cache/Compositor sharing the group).
        share_ctx_ = share_context;

        // Headless ES3 context sharing the display sink's context (issue 0023),
        // so the 2D textures blitted here are visible to the sink/Compositor.
        if (!ctx_.init(share_display, share_context)) {
            AVF_ERROR(TAG, "GlFrameCache: headless context init failed");
            return false;
        }

        // OES texture (SurfaceTexture destination).
        glGenTextures(1, &oes_texture_);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, oes_texture_);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);

        // SurfaceTexture bundle (shared helper) -> decoder window + native handle.
        {
            EnvAttacher att;
            if (!att.ok()) {
                AVF_ERROR(TAG, "GlFrameCache: no JavaVM (call avf::android::set_jvm)");
                return false;
            }
            if (!create_decoder_surface_texture(att.env(), oes_texture_,
                                                width_, height_, st_)) {
                release_decoder_surface_texture(att.env(), st_);
                return false;
            }
        }

        // Blit program (OES -> 2D), quad VBO, FBO for render-to-texture.
        program_ = gl_build_program(kVertexShader, kFragOES);
        if (!program_) return false;
        u_tex_   = glGetUniformLocation(program_, "u_tex");
        u_xform_ = glGetUniformLocation(program_, "u_xform");
        a_pos_   = glGetAttribLocation(program_, "a_pos");
        a_uv_    = glGetAttribLocation(program_, "a_uv");

        if (!quad_.init()) return false;

        glGenFramebuffers(1, &fbo_);

        ctx_.release();

        AVF_INFO(TAG, "GlFrameCache init ok: %dx%d byte_budget=%zu frame_bytes=%zu decoder_win=%p",
                 width_, height_, byte_budget_, frame_bytes_, (void*)st_.decoder_window);
        return true;
    }

    [[nodiscard]] NativeWindowHandle decoder_window() const noexcept {
        return st_.decoder_window;
    }

    bool make_current() { return ctx_.make_current(); }

    // 捕获当前帧，并将其渲染到SurfaceTexture中
    std::shared_ptr<TextureLease> capture_current_lease(int64_t& out_pts_ns) {
        int64_t ts = INT64_MIN;
        bool    got = false;
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(50);

        constexpr auto kPollSlice = std::chrono::microseconds(500);
        while (std::chrono::steady_clock::now() < deadline) {
            if (ASurfaceTexture_updateTexImage(st_.surface_texture) != 0) {
                std::this_thread::sleep_for(kPollSlice);
                continue;
            }
            ts = ASurfaceTexture_getTimestamp(st_.surface_texture);
            if (ts > last_latched_ts_) { got = true; break; }
            std::this_thread::sleep_for(kPollSlice);
        }
        if (!got) {
            AVF_WARN(TAG, "GlFrameCache: no new frame within budget");
            return nullptr;
        }
        last_latched_ts_ = ts;
        out_pts_ns       = ts;

        float xform[16];
        ASurfaceTexture_getTransformMatrix(st_.surface_texture, xform);

        auto lease = acquire_slot_(ts);
        if (!lease || !lease->tex) return nullptr;
        const uint32_t tex = lease->tex;

        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, tex, 0);
        glViewport(0, 0, width_, height_);
        glUseProgram(program_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_EXTERNAL_OES, oes_texture_);
        glUniform1i(u_tex_, 0);
        if (u_xform_ >= 0) glUniformMatrix4fv(u_xform_, 1, GL_FALSE, xform);

        quad_.draw(a_pos_, a_uv_);

        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        // 刷新缓冲区
        glFlush();
        return lease;
    }

    [[nodiscard]] std::shared_ptr<TextureLease> lease_for(uint32_t tex) const {
        if (!tex) return nullptr;
        for (const auto& e : pool_) {
            if (e.lease && e.lease->tex == tex) return e.lease;
        }
        for (const auto& e : retired_) {
            if (e.lease && e.lease->tex == tex) return e.lease;
        }
        return nullptr;
    }

    CachedFrame make_frame(uint32_t tex, int32_t w, int32_t h, ClockTime pts) const {
        CachedFrame f;
        f.texture = tex;
        f.width   = w;
        f.height  = h;
        f.pts     = pts;
        f.texture_lease = lease_for(tex);
        return f;
    }

    CachedFrame make_frame(std::shared_ptr<TextureLease> lease,
                           int32_t w, int32_t h, ClockTime pts) const {
        CachedFrame f;
        f.texture = lease ? lease->tex : 0;
        f.width   = w;
        f.height  = h;
        f.pts     = pts;
        f.texture_lease = std::move(lease);
        return f;
    }

    // Snapshot the pool's PTS in pool order for the pure core queries
    // (avf::frame_pool_*). Pool size is bounded by the byte budget (ADR-0045).
    [[nodiscard]] std::vector<int64_t> pool_pts_() const {
        std::vector<int64_t> pts;
        pts.reserve(pool_.size());
        for (const auto& e : pool_) pts.push_back(e.pts_ns);
        return pts;
    }

    [[nodiscard]] std::shared_ptr<TextureLease> lookup_lease(int64_t target_ns,
                                                             int64_t& out_pts_ns) const {
        const std::vector<int64_t> pts = pool_pts_();
        const int idx = frame_pool_latest_le(pts.data(), pts.size(), target_ns);
        if (idx < 0 || !pool_[idx].lease) return nullptr;
        out_pts_ns = pool_[idx].pts_ns;
        return pool_[idx].lease;
    }

    [[nodiscard]] std::shared_ptr<TextureLease> lookup_exact_lease(int64_t pts_ns) const {
        const std::vector<int64_t> pts = pool_pts_();
        const int idx = frame_pool_exact(pts.data(), pts.size(), pts_ns);
        return idx < 0 ? nullptr : pool_[idx].lease;
    }

    // True iff every lease in pool_ AND retired_ has use_count <= 1 — meaning
    // nothing outside this cache still references any of those textures.
    // Used by VideoTrack to decide when a retired source is safe to destroy
    // without invalidating an in-flight preview frame held by the pump ring.
    [[nodiscard]] bool all_leases_unique() const noexcept {
        for (const auto& e : pool_) {
            if (e.lease && e.lease.use_count() > 1) return false;
        }
        for (const auto& e : retired_) {
            if (e.lease && e.lease.use_count() > 1) return false;
        }
        return true;
    }

    void cleanup_retired() {
        auto it = retired_.begin();
        while (it != retired_.end()) {
            if (!it->lease || it->lease.use_count() <= 1) {
                // Drop the entry; ~TextureLease enqueues its texture to the
                // reaper, which a GL thread in the share group frees. No direct
                // glDeleteTextures here — the lease owns the lifetime.
                it = retired_.erase(it);
            } else {
                ++it;
            }
        }
    }

    void retire_or_delete(Entry e) {
        if (!e.lease || !e.lease->tex) return;
        if (e.lease.use_count() <= 1) {
            // Sole owner: drop now; ~TextureLease enqueues the id to the reaper.
            return;
        }
        // Still referenced downstream (pump ring / hold-last / sink): keep the
        // entry so lease_for() can still resolve it; freed by cleanup_retired
        // once the external reference drops.
        retired_.push_back(std::move(e));
    }

    // 查找小于等于 target_ns 的最后一帧
    uint32_t lookup(int64_t target_ns, int64_t& out_pts_ns) const {
        auto lease = lookup_lease(target_ns, out_pts_ns);
        return lease ? lease->tex : 0;
    }

    // Cached texture with exactly this pts (0 if absent). Used to skip
    // re-decoding a frame already in the pool.
    uint32_t lookup_exact(int64_t pts_ns) const {
        auto lease = lookup_exact_lease(pts_ns);
        return lease ? lease->tex : 0;
    }

    // 查找下一个 PTS 大于 pts_ns 的帧
    uint32_t lookup_after(int64_t pts_ns, int64_t& out_pts_ns) const {
        const std::vector<int64_t> pts = pool_pts_();
        const int idx = frame_pool_after(pts.data(), pts.size(), pts_ns);
        if (idx < 0 || !pool_[idx].lease) return 0;
        out_pts_ns = pool_[idx].pts_ns;
        return pool_[idx].lease->tex;
    }

    // 清空 SurfaceTexture 队列中的帧
    void drain_pre_seek_pending_images() noexcept {
        if (!st_.surface_texture) {
            last_latched_ts_ = INT64_MIN;
            return;
        }
        int drained = 0;
        for (int i = 0; i < 16; ++i) {
            if (ASurfaceTexture_updateTexImage(st_.surface_texture) != 0) {
                break;
            }
            const int64_t ts = ASurfaceTexture_getTimestamp(st_.surface_texture);
            ++drained;
            if (ts <= last_latched_ts_) break;
            last_latched_ts_ = ts;
        }
        if (drained > 0) {
            AVF_INFO(TAG, "GlFrameCache: drained %d pending SurfaceTexture image(s)", drained);
        }
        last_latched_ts_ = INT64_MIN;
    }

    // Reset the new-frame watermark. Call after a seek: the next GOP's keyframe
    // PTS may be smaller than the last latched timestamp.
    void reset_latch() noexcept { last_latched_ts_ = INT64_MIN; }

    [[nodiscard]] size_t cache_size()      const noexcept { return pool_.size(); }
    [[nodiscard]] size_t resident_bytes()  const noexcept {
        return pool_.size() * frame_bytes_;
    }
    void set_byte_budget(size_t bytes) noexcept {
        if (bytes) byte_budget_ = bytes;
    }

    // Anchor a new eviction group (ADR-0045): the NEXT acquired frame starts a
    // new GOP group (its pts becomes the group id). Called by get_frame_at before
    // a keyframe seek + decode, since AVSEEK_FLAG_BACKWARD lands on the keyframe
    // so the first decoded frame is the GOP boundary.
    void begin_new_group() noexcept { next_capture_starts_group_ = true; }

    // Disarm a pending begin_new_group() without touching resident groups. Used
    // when get_frame_at bails before the anchoring frame is acquired, so the flag
    // does not leak onto a later, unrelated acquire and split a GOP (ADR-0045).
    void cancel_pending_group() noexcept { next_capture_starts_group_ = false; }

    // Mark the group owning the frame at `pts` as most-recently-used, so a served
    // cache hit keeps its GOP resident under LRU pressure.
    void touch_pts(int64_t pts) noexcept {
        for (const auto& e : pool_) {
            if (e.pts_ns == pts) { bump_group_stamp_(e.group_id); return; }
        }
    }

    // Resolve a pending begin_new_group() against a frame served from the
    // retained cache (ADR-0045). begin_new_group() arms the NEXT acquire to
    // anchor a group, assuming the post-seek keyframe is freshly blitted. But
    // with the pool retained across misses, that keyframe can instead be served
    // from cache (no acquire), leaving the anchor to land on a later blitted
    // frame and SPLITTING the GOP across group_ids — GOP-aware LRU could then
    // evict the still-needed prefix while refilling the same GOP. When the
    // anchoring frame is cache-served, adopt its existing group so the whole GOP
    // stays under one group_id. No-op once the group is anchored this sweep.
    void adopt_group_from_cached(int64_t pts) noexcept {
        if (!next_capture_starts_group_) return;
        for (const auto& e : pool_) {
            if (e.pts_ns == pts && e.group_id != INT64_MIN) {
                current_group_id_          = e.group_id;
                next_capture_starts_group_ = false;
                return;
            }
        }
    }

    void finish() { glFinish(); }

    void clear() {
        for (auto& e : pool_) retire_or_delete(std::move(e));
        pool_.clear();
        cleanup_retired();
        reset_groups_();
        last_latched_ts_ = INT64_MIN;
    }

    void discard_all_frames() {
        for (auto& e : pool_) retire_or_delete(std::move(e));
        pool_.clear();
        cleanup_retired();
        reset_groups_();
        last_latched_ts_ = INT64_MIN;
    }

    void teardown() {
        if (!ctx_.ready()) return;
        ctx_.make_current();
        // Lease-owned texture lifetime (see TextureLease): dropping the pool /
        // retired entries releases this cache's references. Sole-owned textures
        // are enqueued to the reaper by ~TextureLease and freed by the drain
        // below (ctx_ still current). Textures still referenced externally
        // (a CachedFrame in a downstream ring / hold-last / sink) stay alive —
        // their id is enqueued only when that last reference drops, and a live
        // cache or the Compositor in the same share group reaps it then. No id
        // is ever deleted while referenced, so glGenTextures cannot recycle it
        // into a live frame (the historic clip-boundary "black flash"), and
        // nothing orphans (the historic "teardown leaked N textures").
        pool_.clear();
        retired_.clear();
        gl_reaper_drain(share_ctx_);
        if (fbo_)       glDeleteFramebuffers(1, &fbo_);
        quad_.teardown();
        if (program_)   glDeleteProgram(program_);
        if (oes_texture_) glDeleteTextures(1, &oes_texture_);
        fbo_ = program_ = oes_texture_ = 0;

        {
            EnvAttacher att;
            release_decoder_surface_texture(att.ok() ? att.env() : nullptr, st_);
        }

        ctx_.teardown();
    }

private:
    void reset_groups_() noexcept {
        group_stamp_.clear();
        current_group_id_          = INT64_MIN;
        next_capture_starts_group_ = false;
    }

    void bump_group_stamp_(int64_t group_id) noexcept {
        if (group_id != INT64_MIN) group_stamp_[group_id] = ++lru_seq_;
    }

    // Free one evicted entry, reusing its texture when unreferenced. Returns the
    // freed lease if it can be re-rendered into (for the incoming frame), else
    // nullptr (the entry was retired for deferred GC).
    std::shared_ptr<TextureLease> reuse_or_retire_(Entry e, int64_t pts_ns) {
        if (e.lease && frame_texture_reusable(e.lease.use_count())) {
            // Reuse the SAME lease object (and its texture): extracting the raw
            // id and dropping the lease would enqueue that id for deletion
            // (~TextureLease) while we re-bind it — a use-after-free against the
            // reaper. use_count<=1 guarantees no external holder.
            auto lease = std::move(e.lease);
            lease->pts_ns = pts_ns;
            glBindTexture(GL_TEXTURE_2D, lease->tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width_, height_, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, nullptr);
            glBindTexture(GL_TEXTURE_2D, 0);
            return lease;
        }
        retire_or_delete(std::move(e));  // still referenced: defer to GC
        return nullptr;
    }

    // Snapshot per-entry group id + its group's last-use stamp for the pure
    // GOP-aware LRU policy (frame_pool_lru_group).
    void group_arrays_(std::vector<int64_t>& groups,
                       std::vector<int64_t>& stamps) const {
        groups.reserve(pool_.size());
        stamps.reserve(pool_.size());
        for (const auto& e : pool_) {
            groups.push_back(e.group_id);
            const auto it = group_stamp_.find(e.group_id);
            stamps.push_back(it == group_stamp_.end() ? 0 : it->second);
        }
    }

    // Returns a 2D texture to render this frame into. The GOP Cache holds many
    // keyframe-groups (ADR-0045); when resident bytes exceed the budget it evicts
    // the least-recently-used *whole group* (frame_pool_lru_group), never the
    // group currently being filled — falling back to FIFO-trim of that group when
    // it is the only one resident (a long forward stream). Only the GL lifecycle
    // stays here; the eviction decision is the pure core policy.
    std::shared_ptr<TextureLease> acquire_slot_(int64_t pts_ns) {
        // ctx_ is current here: reap any textures freed by leases dropped on
        // other threads (this cache's or a sibling's in the same share group).
        gl_reaper_drain(share_ctx_);
        cleanup_retired();

        // Assign this frame's eviction group. The first frame after a keyframe
        // seek anchors a new group (begin_new_group); the rest inherit it.
        if (next_capture_starts_group_ || current_group_id_ == INT64_MIN) {
            current_group_id_          = pts_ns;
            next_capture_starts_group_ = false;
        }
        const int64_t group_id = current_group_id_;

        std::shared_ptr<TextureLease> lease;
        // Evict until the incoming frame fits the byte budget.
        while (!pool_.empty() &&
               frame_pool_over_budget(resident_bytes() + frame_bytes_,
                                      byte_budget_)) {
            std::vector<int64_t> groups, stamps;
            group_arrays_(groups, stamps);
            const int64_t victim = frame_pool_lru_group(
                groups.data(), stamps.data(), groups.size(), group_id);
            bool evicted = false;
            if (victim != INT64_MIN) {
                // Evict the LRU group whole. Iterate a snapshot: erasing from a
                // deque while scanning is fine front-to-back with index compaction.
                std::deque<Entry> kept;
                for (auto& e : pool_) {
                    if (e.group_id == victim) {
                        auto reuse = reuse_or_retire_(std::move(e), pts_ns);
                        if (!lease) lease = std::move(reuse);
                        evicted = true;
                    } else {
                        kept.push_back(std::move(e));
                    }
                }
                pool_.swap(kept);
                group_stamp_.erase(victim);
            } else {
                // Only the currently-filling group remains: FIFO-trim its head
                // (oldest streamed frames, farthest behind the cursor).
                Entry e = std::move(pool_.front());
                pool_.pop_front();
                auto reuse = reuse_or_retire_(std::move(e), pts_ns);
                if (!lease) lease = std::move(reuse);
                evicted = true;
            }
            if (!evicted) break;  // safety: nothing evictable (all referenced)
        }
        if (!lease) {
            uint32_t tex = 0;
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width_, height_, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glBindTexture(GL_TEXTURE_2D, 0);
            lease = std::make_shared<TextureLease>(tex, pts_ns, share_ctx_);
        }
        pool_.push_back(Entry{lease, pts_ns, group_id});
        bump_group_stamp_(group_id);
        return lease;
    }

    GlHeadlessContext ctx_;   // shared pbuffer ES3 context (issue 0023)
    GlQuad            quad_;  // shared full-screen quad VBO (issue 0023)

    DecoderSurfaceTexture st_;
    uint32_t oes_texture_ = 0;
    uint32_t program_     = 0;
    int32_t  u_tex_   = -1;
    int32_t  u_xform_ = -1;
    int32_t  a_pos_   = -1;
    int32_t  a_uv_    = -1;
    uint32_t fbo_      = 0;

    int32_t width_  = 0;
    int32_t height_ = 0;
    size_t  byte_budget_ = kDefaultByteBudget;   // ADR-0045: bytes, not frames
    size_t  frame_bytes_ = 0;                     // per-frame cost (w*h*4)
    void*   share_ctx_ = nullptr;  // EGL share-group key for the texture reaper
    std::deque<Entry> pool_;
    std::deque<Entry> retired_;
    int64_t last_latched_ts_ = INT64_MIN;

    // GOP-aware LRU eviction state (ADR-0045). Each frame belongs to a group
    // (its GOP's keyframe pts); group_stamp_ is the group's last-use time.
    std::unordered_map<int64_t, int64_t> group_stamp_;
    int64_t lru_seq_          = 0;          // monotonic use counter
    int64_t current_group_id_ = INT64_MIN;  // group the next acquire inherits
    bool    next_capture_starts_group_ = false;  // next acquire anchors a group
};

// Return a decoded frame's MediaCodec output slot. render=true presents it into
// the SurfaceTexture (so it can be latched); render=false just frees the slot.
// A no-op for non-Surface buffers (e.g. the EOS sentinel).
void release_slot(const BufferPtr& buf, bool render) {
    if (!buf) return;
    if (auto* m = find_meta<AndroidVideoFrameMeta>(buf.get())) m->release_now(render);
}

// 收集器，将解码后的帧收集起来，并将其放入到SurfaceTexture中，等待被渲染
class CollectorSink final : public Element {
public:
    struct Item {
        BufferPtr buffer;          // carries AndroidVideoFrameMeta (codec slot)
        int64_t   pts_ns = 0;
        bool      eos    = false;
    };

    explicit CollectorSink(std::string name, size_t capacity = 12)
        : Element(std::move(name)), cap_(capacity ? capacity : 1) {
        sink_pad_ = add_pad("sink", PadDirection::Sink);
        sink_pad_->set_chain_fn([](Pad* p, BufferPtr buf) -> FlowReturn {
            return static_cast<CollectorSink*>(p->owner())->chain(std::move(buf));
        });
        sink_pad_->set_event_fn([](Pad* p, EventPtr ev) -> bool {
            return static_cast<CollectorSink*>(p->owner())->event(std::move(ev));
        });

        // 专门用于释放解码器的输出槽的线程，解码器的输出槽被释放后，会被返回到这里
        release_thread_ = std::thread([this] { release_loop_(); });
    }

    ~CollectorSink() override {
        {
            std::lock_guard<std::mutex> lk(release_mu_);
            release_stop_ = true;
        }
        release_cv_.notify_all();
        if (release_thread_.joinable()) release_thread_.join();
    }

    [[nodiscard]] Pad* sink_pad() const noexcept { return sink_pad_; }

    // 进入 flushing 状态，并丢弃所有队列中的帧，以便后续的帧被清晰地分隔开来
    void begin_flush() {
        std::deque<Item> drained;
        {
            std::lock_guard<std::mutex> lk(mu_);
            flushing_ = true;
            drained.swap(q_);
            not_empty_cv_.notify_all();
        }
        enqueue_release_batch_(drained);
    }

    void end_flush() {
        std::lock_guard<std::mutex> lk(mu_);
        flushing_ = false;
    }

    bool wait_flushed(uint32_t seqnum) {
        std::unique_lock<std::mutex> lk(mu_);
        flush_cv_.wait(lk, [&] { return stop_ || flushed_seqnum_ == seqnum; });
        return !stop_;
    }

    // 阻塞式 pop 带有超时。返回 false 如果超时或停止了。
    bool pop(Item& out, int timeout_ms) {
        std::unique_lock<std::mutex> lk(mu_);
        if (!not_empty_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms),
                                    [&] { return stop_ || !q_.empty(); })) {
            return false;
        }
        if (stop_ || q_.empty()) return false;
        out = std::move(q_.front());
        q_.pop_front();
        return true;
    }

    void stop() {
        std::deque<Item> drained;
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
            drained.swap(q_);
            not_empty_cv_.notify_all();
            flush_cv_.notify_all();
        }
        enqueue_release_batch_(drained);
    }

private:
    // 将解码后的帧收集起来，并将其放入到SurfaceTexture中，等待被渲染
    FlowReturn chain(BufferPtr buf) {
        std::unique_lock<std::mutex> lk(mu_);
        if (stop_ || flushing_) {
            const bool stopping = stop_;
            lk.unlock();
            // 丢弃预FlushStop / 关闭帧，但返回其解码器的输出槽到释放线程 —
            // 绝不能在这里在ALooper上释放解码器的输出槽，否则会死锁
            enqueue_release_(std::move(buf));
            return stopping ? FlowReturn::Flushing : FlowReturn::Ok;
        }
        const int64_t pts = (buf && buf->pts.is_valid()) ? buf->pts.nanoseconds() : 0;
        q_.push_back(Item{std::move(buf), pts, false});
        not_empty_cv_.notify_one();
        return FlowReturn::Ok;
    }

    bool event(EventPtr ev) {
        if (!ev) return true;
        switch (ev->type()) {
            case EventType::FlushStart: {
                std::deque<Item> drained;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    flushing_ = true;
                    drained.swap(q_);
                    not_empty_cv_.notify_all();
                }
                enqueue_release_batch_(drained);   // off the ALooper
                break;
            }
            case EventType::FlushStop: {
                std::lock_guard<std::mutex> lk(mu_);
                flushing_       = false;
                flushed_seqnum_ = ev->seqnum();
                flush_cv_.notify_all();
                break;
            }
            case EventType::Eos: {
                std::lock_guard<std::mutex> lk(mu_);
                q_.push_back(Item{nullptr, 0, true});
                not_empty_cv_.notify_one();
                break;
            }
            default:
                break;   // caps / segment: accepted; pts is read off buffers.
        }
        return true;
    }

    void enqueue_release_(BufferPtr buf) {
        if (!buf) return;
        {
            std::lock_guard<std::mutex> lk(release_mu_);
            release_q_.push_back(Item{std::move(buf), 0, false});
        }
        release_cv_.notify_one();
    }

    // Hand a drained batch of codec slots to the release thread.
    void enqueue_release_batch_(std::deque<Item>& items) {
        {
            std::lock_guard<std::mutex> lk(release_mu_);
            for (auto& it : items) {
                if (it.buffer) release_q_.push_back(std::move(it));
            }
        }
        items.clear();
        release_cv_.notify_one();
    }

    // 专门用于释放解码器的输出槽的线程，绝不能在解码器的ALooper上释放解码器的输出槽，否则会死锁
    void release_loop_() {
        for (;;) {
            std::deque<Item> batch;
            {
                std::unique_lock<std::mutex> lk(release_mu_);
                release_cv_.wait(lk, [&] {
                    return release_stop_ || !release_q_.empty();
                });
                if (release_stop_ && release_q_.empty()) return;
                batch.swap(release_q_);
            }
            for (auto& it : batch) release_slot(it.buffer, false);
        }
    }

    Pad*                    sink_pad_ = nullptr;
    [[maybe_unused]] const size_t cap_;   // soft hint for a future input-side high-watermark
    std::mutex              mu_;
    std::condition_variable not_empty_cv_;
    std::condition_variable flush_cv_;
    std::deque<Item>        q_;
    bool                    flushing_      = false;
    bool                    stop_          = false;
    uint32_t                flushed_seqnum_ = 0;

    // --- off-looper codec-slot release ---
    std::thread             release_thread_;
    std::mutex              release_mu_;
    std::condition_variable release_cv_;
    std::deque<Item>        release_q_;
    bool                    release_stop_  = false;
};

}  // namespace

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------
struct VideoTrackSource::Impl {
    std::string name;

    // Source — mutually exclusive (mirrors FfmpegDemux).
    std::string source_url;
    int         source_fd = -1;

    // Shared EGL handles from the display sink (opaque). Step 3 uses these to
    // create a sharing context for the headless decode/blit path.
    void* egl_display = nullptr;
    void* egl_share   = nullptr;
    void* egl_config  = nullptr;

    // Internal decode graph: demux -> vdec -> collector, owned by a Pipeline.
    std::unique_ptr<Pipeline>             pipeline;
    std::shared_ptr<ffmpeg::FfmpegDemux>  demux;
    std::shared_ptr<AndroidVideoDecoder>  vdec;
    std::shared_ptr<CollectorSink>        collector;

    // Headless GL: decode SurfaceTexture + OES->2D blit + GOP texture pool.
    // Created in open() only when shared EGL handles were provided.
    std::unique_ptr<GlFrameCache> gl;

    bool      opened = false;
    ClockTime duration{kClockTimeNone};

    // Video stream description (from the demux's video pad caps).
    int32_t width  = 0;
    int32_t height = 0;

    // Monotonic seek seqnum (>=1; 0 is reserved for the demux's internal seek).
    uint32_t seek_seqnum = 0;
    // Serializes get_frame_at / advance_next (single-flight is the caller's
    // contract; this is a cheap belt-and-suspenders guard).
    std::mutex get_mu;

    // --- streaming forward state (ADR-0004) --------------------------------
    // True while the demux is free-running for continuous forward decode
    // (advance_next). A get_frame_at jump pauses the demux and clears this, so
    // the next advance_next resumes streaming from the new position.
    bool     streaming         = false;
    // PTS of the last frame handed out (by get_frame_at or advance_next). The
    // streaming cursor: advance_next returns the next frame strictly after it.
    int64_t  last_returned_pts = INT64_MIN;
    // True iff the decoder is parked to continue immediately after
    // last_returned_pts, so a forward advance continues without walking cache
    // holes: set by the force/MISS get_frame_at path (it decodes keyframe..T
    // and parks the demux at the decoded frontier) and by streaming
    // advance_next; CLEARED by
    // the cache-HIT fast path (which returns one frame out of a sparse scrub
    // cache). is_forward_primed() reports this to the pump so it can pre-warm a
    // HIT landing before play instead of jumping ahead through the holes.
    bool     forward_primed    = false;
    // Diagnostics for the risk-gate self-test.
    uint64_t frames_streamed   = 0;
};

// ---------------------------------------------------------------------------
// Ctor / dtor
// ---------------------------------------------------------------------------
VideoTrackSource::VideoTrackSource(std::string name) : impl_(std::make_unique<Impl>()) {
    impl_->name = std::move(name);
}

VideoTrackSource::~VideoTrackSource() {
    if (impl_) close();
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------
void VideoTrackSource::set_source_url(std::string url) {
    impl_->source_url = std::move(url);
    impl_->source_fd  = -1;
}

void VideoTrackSource::set_source_fd(int fd) {
    impl_->source_fd = fd;
    impl_->source_url.clear();
}

void VideoTrackSource::set_shared_egl_context(void* display, void* share_context,
                                         void* config) noexcept {
    impl_->egl_display = display;
    impl_->egl_share   = share_context;
    impl_->egl_config  = config;
}

Result<void> VideoTrackSource::open() {
    if (impl_->opened) return ok();

    if (impl_->source_url.empty() && impl_->source_fd < 0) {
        return fail(ErrorCode::InvalidState,
                    "VideoTrackSource: no source set (call set_source_url/fd)");
    }

    impl_->pipeline = std::make_unique<Pipeline>(impl_->name + "-pipeline");

    impl_->demux = std::make_shared<ffmpeg::FfmpegDemux>(impl_->name + "-demux");
    if (impl_->source_fd >= 0) {
        impl_->demux->set_source_fd(impl_->source_fd);
    } else {
        impl_->demux->set_source_url(impl_->source_url);
    }
    impl_->pipeline->add(impl_->demux);
    if (impl_->demux->change_state(State::Paused) == StateChangeReturn::Failure) {
        close();
        return fail(ErrorCode::IoFailed, "VideoTrackSource: demux failed to open source");
    }

    Pad* vp = impl_->demux->video_pad();
    if (!vp) {
        close();
        return fail(ErrorCode::NotSupported, "VideoTrackSource: source has no video stream");
    }

    CapsPtr vcaps = vp->current_caps();
    if (vcaps && !vcaps->is_empty()) {
        const auto& s = vcaps->structure_at(0);
        if (const auto* w = s.find("width");  w && w->is<int64_t>()) {
            impl_->width = static_cast<int32_t>(w->as<int64_t>());
        }
        if (const auto* h = s.find("height"); h && h->is<int64_t>()) {
            impl_->height = static_cast<int32_t>(h->as<int64_t>());
        }
    }
    impl_->duration = impl_->demux->duration();

    if (!(impl_->egl_display && impl_->egl_share)) {
        close();
        return fail(ErrorCode::InvalidState,
                    "VideoTrackSource: no shared EGL context (call set_shared_egl_context)");
    }
    if (impl_->width <= 0 || impl_->height <= 0) {
        close();
        return fail(ErrorCode::NegotiationFailed, "VideoTrackSource: unknown video size");
    }

    impl_->gl = std::make_unique<GlFrameCache>();
    if (!impl_->gl->init(impl_->egl_display, impl_->egl_share, impl_->egl_config,
                         impl_->width, impl_->height, kDefaultByteBudget)) {
        close();
        return fail(ErrorCode::Internal, "VideoTrackSource: GL cache init failed");
    }

    impl_->vdec = std::make_shared<AndroidVideoDecoder>(impl_->name + "-vdec");
    impl_->vdec->set_output_mode(VideoDecoderOutputMode::Surface);
    impl_->vdec->set_output_surface(impl_->gl->decoder_window());

    impl_->collector = std::make_shared<CollectorSink>(impl_->name + "-collector");

    impl_->pipeline->add(impl_->vdec);
    impl_->pipeline->add(impl_->collector);

    if (auto r = Pad::link(vp, impl_->vdec->sink_pad()); !r) {
        close();
        return fail(ErrorCode::Internal, "VideoTrackSource: link demux->vdec failed");
    }
    if (auto r = Pad::link(impl_->vdec->src_pad(), impl_->collector->sink_pad()); !r) {
        close();
        return fail(ErrorCode::Internal, "VideoTrackSource: link vdec->collector failed");
    }

    // 将解码器的输出caps传递给收集器
    if (vcaps) {
        if (auto efn = impl_->vdec->sink_pad()->event_fn()) {
            efn(impl_->vdec->sink_pad(), Event::make_caps(vcaps));
        }
    }

    // 将解码器和收集器的状态设置为暂停，以便解码器开始解码和收集器开始收集帧
    if (impl_->pipeline->change_state(State::Paused) == StateChangeReturn::Failure) {
        close();
        return fail(ErrorCode::Internal, "VideoTrackSource: graph failed to reach PAUSED");
    }

    impl_->opened = true;
    AVF_INFO(TAG, "[%s] opened: %dx%d duration=%lldus source=%s",
             impl_->name.c_str(), impl_->width, impl_->height,
             (long long)impl_->duration.microseconds(),
             impl_->source_fd >= 0 ? "fd" : impl_->source_url.c_str());
    return ok();
}

void VideoTrackSource::close() {
    // Wake any worker blocked in collector->pop() before tearing down.
    if (impl_->collector) impl_->collector->stop();

    // Walk the whole graph to NULL first: this stops the demux read task and
    // the codec (which is writing into our SurfaceTexture) before we destroy
    // the GL cache that owns that SurfaceTexture.
    if (impl_->pipeline) {
        (void)impl_->pipeline->change_state(State::Null);
    } else if (impl_->demux) {
        (void)impl_->demux->change_state(State::Null);
    }

    // Drop elements (decoder before the GL cache it renders into), then GL.
    impl_->collector.reset();
    impl_->vdec.reset();
    impl_->gl.reset();
    impl_->demux.reset();
    impl_->pipeline.reset();

    impl_->opened            = false;
    impl_->duration          = kClockTimeNone;
    impl_->width             = 0;
    impl_->height            = 0;
    impl_->streaming         = false;
    impl_->forward_primed    = false;
    impl_->last_returned_pts = INT64_MIN;
    impl_->frames_streamed   = 0;
    AVF_INFO(TAG, "[%s] close", impl_->name.c_str());
}

Result<void> VideoTrackSource::get_frame_at(ClockTime source_time, CachedFrame& out,
                                            bool force_decode,
                                            const std::function<bool()>& should_abort) {
    std::lock_guard<std::mutex> guard(impl_->get_mu);

    if (!impl_->opened || !impl_->gl || !impl_->collector || !impl_->demux) {
        return fail(ErrorCode::InvalidState, "VideoTrackSource: not open");
    }
    impl_->gl->make_current();  // bind our context (may have been displaced)

    // Clamp the requested time into [0, duration).
    const int64_t dur_ns =
        (impl_->duration.is_valid() && impl_->duration.nanoseconds() > 0)
            ? impl_->duration.nanoseconds()
            : 0;
    const int64_t target_ns = clamp_source_time_ns(
        source_time.is_valid() ? source_time.nanoseconds() : 0, dur_ns);

    // 快速路径：缓存命中，直接返回，无需解码。两道闸：（1）contiguous bracket —— floor
    // 帧（lookup 命中的 <=target 最近帧）的下一缓存帧必须与其相邻（同一连续解码段）且
    // > target，确保 floor 真正夹住 target；（2）cache_floor_is_exact 再确认 floor 紧邻
    // target。ADR-0045：多 GOP 常驻后，pool 含多段不连续缓存区，全局 has_after 会被远处
    // GOP 的帧满足——单 GOP 时 T 落在段尾之后本应 MISS 去解码精确帧，多 GOP 却会返回
    // 至多 100ms 陈旧的 floor（帧精度回归）。改用 lookup_after(floor)+contiguity 把“天花板
    // 必须与 floor 同段相邻”这一原有语义补回。floor 落空洞/段尾 → 退回下方 seek+解码。
    // 例外（无需天花板即可 HIT）：floor 距 target 不足一帧（cache_floor_covers_target）时，
    // floor 数学上就是覆盖 target 的那一帧，中间不可能有未解码帧 —— 此时天花板即使被 LRU
    // 淘汰也照样命中，避免转场附近来回 seek 反复重解同一帧、闪代理帧。at_source_end 是同一
    // 规则在 clip 末尾的特例。force_decode 同样跳过此路径，强制精确解码。
    constexpr int64_t kFloorExactToleranceNs = 100'000'000LL;  // 100ms (~3 帧@30fps)
    if (!force_decode) {
        int64_t hit_pts = 0;
        int64_t ceil_pts = 0;
        const int64_t fdur    = impl_->demux->video_frame_duration_ns();
        const int64_t max_gap = contiguity_gap_ns(fdur);
        uint32_t tex = impl_->gl->lookup(target_ns, hit_pts);
        // Clip-end exception: the floor frame legitimately has NO cached successor
        // when it is the source's LAST frame — lookup_after fails not because of a
        // hole (a later GOP not yet decoded) but because no later frame exists at
        // all. Re-decoding there is futile: the seek+decode below just lands on the
        // same last frame. Without this, a back-and-forth scrub whose turn-around
        // sits on the final frame (e.g. a transition tail at the clip's end) MISSes
        // and pays a full flush+seek+decode (~230ms) on EVERY revisit, showing a
        // proxy each time — the transition jitter. cache_floor_is_exact below still
        // requires target≈floor, so a genuine mid-clip hole (floor far from target)
        // is unaffected and still MISSes to decode the exact frame.
        const int64_t dur_ns =
            impl_->duration.is_valid() ? impl_->duration.nanoseconds() : 0;
        const bool at_source_end = dur_ns > 0 && (hit_pts + max_gap >= dur_ns);
        // Floor-covers-target: floor is within one frame of target, so it is THE
        // covering frame — no undecoded frame can sit between them and the ceiling
        // is unnecessary. Fixes the mid-clip back-and-forth scrub that MISSed on
        // every revisit because the pump's warm re-prime kept LRU-evicting the
        // ceiling frame, re-decoding the same exact frame and flashing a proxy.
        const bool floor_covers =
            cache_floor_covers_target(hit_pts, target_ns, fdur);
        const bool bracketed =
            tex &&
            ((impl_->gl->lookup_after(hit_pts, ceil_pts) && ceil_pts > target_ns &&
              cache_next_is_contiguous(hit_pts, ceil_pts, max_gap)) ||
             floor_covers ||
             at_source_end);
        if (bracketed &&
            cache_floor_is_exact(hit_pts, target_ns, kFloorExactToleranceNs)) {
            AVF_INFO(TAG, "get_frame_at %lldus: cache HIT tex=%u pts=%lldus",
                     (long long)(target_ns / 1000), tex, (long long)(hit_pts / 1000));
            impl_->gl->touch_pts(hit_pts);  // keep this GOP resident under LRU
            out = impl_->gl->make_frame(tex, impl_->width, impl_->height,
                                        ClockTime(hit_pts));
            // Establish the streaming cursor at the jumped-to frame. The cache
            // around it is sparse (scrub landing points), so NOT primed for a
            // contiguous forward advance — the pump must pre-warm before play.
            impl_->last_returned_pts = hit_pts;
            impl_->streaming         = false;
            impl_->forward_primed    = false;
            return ok();
        }
    }

    // ADR-0045 / issue 0043: forward-decode-vs-seek. Before paying for a flush +
    // keyframe seek, check whether the target is a short forward hop from the
    // streaming cursor. If so, decode forward (no flush/seek): always correct,
    // and cheaper when the cursor already sits past/near the target's keyframe
    // (seek_prefer_forward_decode weighs frames(cursor->T) against the flush
    // overhead + frames(keyframe->T)). Degrades to the seek path below when the
    // container has no index, the hop is too long, or the move is backward.
    if (!force_decode && impl_->forward_primed &&
        impl_->last_returned_pts != INT64_MIN) {
        const int64_t frame_dur = impl_->demux->video_frame_duration_ns();
        const ClockTime kf      = impl_->demux->floor_keyframe(ClockTime(target_ns));
        const int64_t kf_ns     = kf.is_valid() ? kf.nanoseconds() : INT64_MIN;
        const int64_t flush_equiv_frames =
            (frame_dur > 0) ? (kFlushEquivNs / frame_dur) : 0;
        if (seek_prefer_forward_decode(impl_->last_returned_pts, target_ns, kf_ns,
                                       frame_dur, kMaxForwardFrames,
                                       flush_equiv_frames)) {
            AVF_INFO(TAG,
                     "get_frame_at %lldus: forward-decode from cursor=%lldus "
                     "(kf=%lldus dur=%lldus)",
                     (long long)(target_ns / 1000),
                     (long long)(impl_->last_returned_pts / 1000),
                     (long long)(kf_ns == INT64_MIN ? -1 : kf_ns / 1000),
                     (long long)(frame_dur / 1000));
            // Snapshot positioning state: advance_next_locked mutates the cursor
            // and streaming flag as it decodes. If the forward attempt does not
            // land cleanly we restore these before falling through to the seek
            // path, so a subsequent seek-path error return leaves the source
            // exactly as it was on entry (no moved cursor / stale streaming).
            const int64_t saved_cursor    = impl_->last_returned_pts;
            const bool    saved_streaming = impl_->streaming;
            const bool    saved_primed    = impl_->forward_primed;
            CachedFrame  fwd;
            bool         eos = false;
            Result<void> rc  = ok();
            int          guard_steps = static_cast<int>(kMaxForwardFrames) + 4;
            while (impl_->last_returned_pts < target_ns && guard_steps-- > 0) {
                rc = advance_next_locked(fwd, eos);
                if (!rc || eos) break;
            }
            if (rc && impl_->last_returned_pts >= target_ns) {
                int64_t hit_pts = 0;
                if (uint32_t tex = impl_->gl->lookup(target_ns, hit_pts);
                    tex && cache_floor_is_exact(hit_pts, target_ns,
                                                kFloorExactToleranceNs)) {
                    // Park the source like every other get_frame_at landing: the
                    // caller is a positioning/scrub call, so stop the demux (the
                    // collector stays open — in-flight forward frames are valid).
                    // forward_primed=true so a following advance_next resumes from
                    // this frontier without a re-seek (same as the seek+decode
                    // landing below), rather than the demux churning while idle.
                    impl_->demux->change_state(State::Paused);
                    impl_->gl->touch_pts(hit_pts);   // keep this GOP resident
                    out = impl_->gl->make_frame(tex, impl_->width, impl_->height,
                                                ClockTime(hit_pts));
                    impl_->last_returned_pts = hit_pts;
                    impl_->streaming         = false;
                    impl_->forward_primed    = true;
                    AVF_INFO(TAG,
                             "get_frame_at %lldus: forward-decode HIT tex=%u pts=%lldus",
                             (long long)(target_ns / 1000), tex,
                             (long long)(hit_pts / 1000));
                    return ok();
                }
            }
            AVF_WARN(TAG,
                     "get_frame_at %lldus: forward-decode did not land "
                     "(cursor=%lldus) -> falling back to seek",
                     (long long)(target_ns / 1000),
                     (long long)(impl_->last_returned_pts / 1000));
            // Roll back the attempt's side effects; the seek path re-establishes
            // demux/collector state (begin_flush + seek) and sets the final
            // cursor itself on success, or leaves this restored state on error.
            impl_->last_returned_pts = saved_cursor;
            impl_->streaming         = saved_streaming;
            impl_->forward_primed    = saved_primed;
        }
    }

    AVF_INFO(TAG, "get_frame_at %lldus: cache MISS -> seek+decode",
             (long long)(target_ns / 1000));

    // ADR-0045: DO NOT discard the pool on a miss. Retain previously decoded
    // GOPs so back-and-forth A/B scrub re-hits above; the byte budget + GOP-aware
    // LRU (acquire_slot_) bound memory. The GOP group is anchored just before the
    // decode loop (below), NOT here: arming it before the seek's early-return
    // points (pipeline-start failure, cancelled wait_flushed) would leave the
    // anchor flag armed on an unrelated later acquire and split a GOP.
    impl_->gl->drain_pre_seek_pending_images();

    // 未命中：seek 到 keyframe 并解码到 T。
    if (impl_->pipeline->current_state() != State::Playing) {
        if (impl_->pipeline->change_state(State::Playing) ==
            StateChangeReturn::Failure) {
            return fail(ErrorCode::Internal, "VideoTrackSource: cannot start decode graph");
        }
    }

    AVF_INFO(TAG, "get_frame_at: demux state before resume=%d",
             static_cast<int>(impl_->demux->current_state()));
    if (impl_->demux->current_state() != State::Playing) {
        impl_->demux->change_state(State::Playing);
    }
    AVF_INFO(TAG, "get_frame_at: demux state after resume=%d",
             static_cast<int>(impl_->demux->current_state()));

    const uint32_t seqnum = ++impl_->seek_seqnum;
    impl_->collector->begin_flush();   // 解除阻塞 chain + 丢弃 pre-seek 帧
    impl_->gl->reset_latch();          // 下一个 keyframe PTS 可能小于最后一个 latch
    AVF_INFO(TAG, "get_frame_at: begin_flush done, issuing seek seq=%u", seqnum);
    // AVSEEK_FLAG_BACKWARD 跳转到 keyframe 在 target_ns 之下。
    impl_->demux->seek(ClockTime(target_ns), seqnum);
    // Confirm the seek against the demux's own commit point (bounded), not the
    // FLUSH_STOP event - a lost FLUSH_STOP then times out instead of parking the
    // scrub forever. FLUSH_STOP still arrives and clears downstream flushing;
    // clearing it here too keeps the post-seek decode from waiting on a lagging
    // flush event.
    if (!impl_->demux->wait_seek_applied(seqnum, /*timeout_ms=*/2000)) {
        return fail(ErrorCode::Timeout, "VideoTrackSource: seek timed out");
    }
    impl_->collector->end_flush();
    AVF_INFO(TAG, "get_frame_at: seek applied seq=%u, draining", seqnum);

    // Anchor the GOP group now that the seek has flushed: AVSEEK_FLAG_BACKWARD
    // lands on a keyframe, so the first frame acquired in the loop below is the
    // GOP boundary. (If that keyframe is served from the retained cache instead
    // of blitted, adopt_group_from_cached resolves the anchor to its group.)
    impl_->gl->begin_new_group();

    // 收集器，收集 post-seek 帧，并将其缓存（keyframe..T）。
    // 停止一旦一个帧超过 T（前一个缓存的帧覆盖 T）或 at EOS。
    // 每个 popped 缓存的 codec 槽被返回 exactly once。
    SeekLanding landing;
    uint32_t target_tex = 0, first_tex = 0;
    std::shared_ptr<TextureLease> target_lease;
    std::shared_ptr<TextureLease> first_lease;
    int      budget = 1200;   // 防止无限循环
    // SurfaceTexture can still hold a pre-seek image even after the codec /
    // collector flush has completed. After release_slot(render=true), the
    // frame we latch should be the same frame the CollectorSink just popped;
    // if its timestamp is far away, it is a stale queued image. Ignore it and
    // keep draining until a post-seek frame reaches the SurfaceTexture.
    constexpr int64_t kSurfacePtsToleranceNs = 100'000'000LL;  // 100ms
    CollectorSink::Item item;

    while (budget-- > 0) {
        // 过期即弃: an interactive scrub that has been superseded by a newer seek
        // abandons here between frames (never mid-flush). We drop whatever partial
        // landing we have; the caller (do_seek) discards a stale result anyway
        // (latest-wins), so freeing the decoder for the newest target is the win.
        if (should_abort && should_abort()) {
            AVF_INFO(TAG, "get_frame_at %lldus: aborted (superseded) budget=%d",
                     (long long)(target_ns / 1000), budget);
            break;
        }
        if (!impl_->collector->pop(item, /*timeout_ms=*/500)) break;  // stall/stop
        if (item.eos) break;

        const int64_t pts = item.pts_ns;
        if (auto cached_lease = impl_->gl->lookup_exact_lease(pts)) {
            // The post-seek keyframe/prefix can be served straight from the
            // retained pool. Anchor the pending group to this cached frame's
            // group so freshly blitted frames of the same GOP don't start a new,
            // split group (see adopt_group_from_cached).
            impl_->gl->adopt_group_from_cached(pts);
            release_slot(item.buffer, false);            // already have it
            impl_->gl->touch_pts(pts);                   // re-served: keep resident
            const SeekLandingStep st = seek_landing_observe(landing, pts, target_ns);
            if (st.is_first)  { first_tex  = cached_lease->tex; first_lease  = cached_lease; }
            if (st.is_target) { target_tex = cached_lease->tex; target_lease = cached_lease; }
            if (st.stop) break;
            continue;
        }

        release_slot(item.buffer, true);                // present into SurfaceTexture
        int64_t latched = 0;
        auto lease = impl_->gl->capture_current_lease(latched);
        if (!lease || !lease->tex) continue;              // missed the latch; skip
        if (seek_frame_is_stale(pts, latched, kSurfacePtsToleranceNs)) {
            AVF_WARN(TAG,
                     "get_frame_at %lldus: skip stale SurfaceTexture frame "
                     "item_pts=%lldus latched=%lldus delta=%lldus",
                     (long long)(target_ns / 1000),
                     (long long)(pts / 1000),
                     (long long)(latched / 1000),
                     (long long)((latched >= pts ? latched - pts : pts - latched) / 1000));
            continue;
        }
        const SeekLandingStep st = seek_landing_observe(landing, latched, target_ns);
        if (st.is_first)  { first_tex  = lease->tex; first_lease  = lease; }
        if (st.is_target) { target_tex = lease->tex; target_lease = lease; }
        if (st.stop) break;                              // overshot
    }

    // Stop reading once the target is bracketed, but leave the collector open:
    // decoder output already in flight is valid forward data. Putting the
    // collector back into flushing here would drop the first post-overshoot
    // frame if advance_next serves the overshoot from cache before starting
    // streaming.
    impl_->demux->change_state(State::Paused);

    uint32_t chosen = 0;
    int64_t  chosen_pts = INT64_MIN;
    switch (seek_landing_choose(landing, target_ns, kSurfacePtsToleranceNs)) {
    case SeekLandingPick::Target:
        chosen     = target_tex;
        chosen_pts = landing.target_pts;
        if (!target_lease) target_lease = impl_->gl->lease_for(target_tex);
        break;
    case SeekLandingPick::NearFutureFirst:
        // The target falls before the first decoded frame but that first frame
        // is nearby (e.g. after a sparse/keyframe seek): use it as a pragmatic
        // preview frame. A frame far in the future is rejected (None) — that was
        // the root cause of paused backward-seek showing the wrong full-screen
        // track (e.g. target 2.6s returning 9.0s).
        chosen       = first_tex;
        chosen_pts   = landing.first_pts;
        target_lease = first_lease ? first_lease : impl_->gl->lease_for(first_tex);
        AVF_WARN(TAG,
                 "get_frame_at %lldus: using near-future first frame pts=%lldus",
                 (long long)(target_ns / 1000),
                 (long long)(chosen_pts / 1000));
        break;
    case SeekLandingPick::None:
        if (first_tex) {
            AVF_WARN(TAG,
                     "get_frame_at %lldus: reject distant first frame pts=%lldus",
                     (long long)(target_ns / 1000),
                     (long long)(landing.first_pts / 1000));
        }
        break;
    }
    if (!chosen) {
        AVF_WARN(TAG, "get_frame_at %lldus: no frame decoded (budget=%d)",
                 (long long)(target_ns / 1000), budget);
        // Nothing was acquired (e.g. only stale-skipped frames): disarm the group
        // anchor so it does not leak onto a later, unrelated acquire.
        impl_->gl->cancel_pending_group();
        return fail(ErrorCode::NotFound, "VideoTrackSource: no frame decoded for time");
    }
    impl_->gl->finish();   // 在 sink 采样之前进行跨上下文同步
    AVF_INFO(TAG, "get_frame_at %lldus: decoded chosen tex=%u pts=%lldus",
             (long long)(target_ns / 1000), chosen, (long long)(chosen_pts / 1000));
    out = impl_->gl->make_frame(target_lease ? target_lease
                                             : impl_->gl->lease_for(chosen),
                                impl_->width, impl_->height, ClockTime(chosen_pts));
    // demux 被暂停在上面的；建立流式 cursor，以便一个 following
    // advance_next() 从这里开始继续解码（无需重新 seek）。
    impl_->last_returned_pts = chosen_pts;
    impl_->streaming         = false;
    // A force/MISS decode leaves the demux parked at the seek frontier; the
    // next advance_next resumes streaming without a re-seek. Primed for play.
    impl_->forward_primed    = true;
    AVF_INFO(TAG, "get_frame_at %lldus: returning ok (tex=%u)",
             (long long)(target_ns / 1000), chosen);
    return ok();
}

// 连续解码，获取下一帧，并将其渲染到SurfaceTexture中
Result<void> VideoTrackSource::advance_next(CachedFrame& out, bool& reached_eos) {
    std::lock_guard<std::mutex> guard(impl_->get_mu);
    return advance_next_locked(out, reached_eos);
}

// advance_next() with impl_->get_mu already held (see header). get_frame_at()'s
// forward-decode path drives this in a loop under the same lock.
Result<void> VideoTrackSource::advance_next_locked(CachedFrame& out,
                                                   bool& reached_eos) {
    reached_eos = false;

    if (!impl_->opened || !impl_->gl || !impl_->collector || !impl_->demux) {
        return fail(ErrorCode::InvalidState, "VideoTrackSource: not open");
    }
    impl_->gl->make_current();  // bind our context (may have been displaced)

    // 快速路径：下一帧已经缓存，直接返回。ADR-0045：多 GOP 常驻后，pool 可能含多段
    // 不连续的缓存区；lookup_after 是全局“游标之后最小 pts”，可能落到远处 GOP。必须只
    // 接受与游标真正相邻的后继帧（cache_next_is_contiguous），否则会跨解码空洞跳帧、
    // 破坏 seek→play 连续性——此时退回下方流式解码把空洞补上。
    {
        int64_t nxt_pts = 0;
        if (uint32_t tex = impl_->gl->lookup_after(impl_->last_returned_pts, nxt_pts)) {
            const int64_t max_gap =
                contiguity_gap_ns(impl_->demux->video_frame_duration_ns());
            if (cache_next_is_contiguous(impl_->last_returned_pts, nxt_pts, max_gap)) {
                impl_->gl->touch_pts(nxt_pts);   // keep this GOP resident under LRU
                impl_->last_returned_pts = nxt_pts;
                out = impl_->gl->make_frame(tex, impl_->width, impl_->height,
                                            ClockTime(nxt_pts));
                return ok();
            }
            // A far-GOP frame across a hole: fall through to streaming decode.
        }
    }

    if (!impl_->streaming) {
        if (impl_->pipeline->current_state() != State::Playing &&
            impl_->pipeline->change_state(State::Playing) ==
                StateChangeReturn::Failure) {
            return fail(ErrorCode::Internal, "VideoTrackSource: cannot start decode graph");
        }
        impl_->collector->end_flush();
        if (impl_->demux->current_state() != State::Playing) {
            impl_->demux->change_state(State::Playing);
        }
        impl_->streaming = true;
        impl_->forward_primed = true;
        AVF_INFO(TAG, "[%s] streaming forward: started at pts=%lldus",
                 impl_->name.c_str(),
                 impl_->last_returned_pts == INT64_MIN
                     ? -1
                     : (long long)(impl_->last_returned_pts / 1000));
    }

    // 收集器，获取下一帧，并将其渲染到SurfaceTexture中
    CollectorSink::Item item;
    int budget = 240;   // 防止无限循环
    while (budget-- > 0) {
        if (!impl_->collector->pop(item, /*timeout_ms=*/200)) {
            return fail(ErrorCode::Timeout, "VideoTrackSource: forward stream stalled");
        }
        if (item.eos) {
            reached_eos = true;
            out = CachedFrame{};   // empty: no frame at EOS
            AVF_INFO(TAG, "[%s] streaming forward: EOS after %llu frames",
                     impl_->name.c_str(),
                     (unsigned long long)impl_->frames_streamed);
            return ok();
        }
        const int64_t pts = item.pts_ns;
        // Drop anything we've already handed out (defensive: a duplicate from a
        // prior cache serve, or a frame <= the cursor after a resume).
        if (pts <= impl_->last_returned_pts) {
            release_slot(item.buffer, false);
            continue;
        }
        // Dedup against the retained pool (ADR-0045), mirroring the seek decode
        // loop: with multi-GOP retention a frame at this pts may already be
        // cached (e.g. the read-ahead contiguity gate rejected a cached
        // successor and fell through to here). Re-blitting would push a second
        // entry with a duplicate pts key. Serve the resident frame instead.
        if (auto cached = impl_->gl->lookup_exact_lease(pts)) {
            release_slot(item.buffer, false);
            impl_->gl->touch_pts(pts);
            impl_->last_returned_pts = pts;
            out = impl_->gl->make_frame(cached, impl_->width, impl_->height,
                                        ClockTime(pts));
            return ok();
        }
        release_slot(item.buffer, true);              // present into SurfaceTexture
        int64_t latched = 0;
        auto lease = impl_->gl->capture_current_lease(latched);
        if (!lease || !lease->tex) {
            continue;           // missed the latch; try next
        }
        impl_->gl->finish();                          // cross-context safe
        impl_->last_returned_pts = latched;
        ++impl_->frames_streamed;
        out = impl_->gl->make_frame(lease, impl_->width, impl_->height,
                                    ClockTime(latched));
        return ok();
    }
    return fail(ErrorCode::Timeout, "VideoTrackSource: forward stream budget exhausted");
}

// 获取下一帧
Result<void> VideoTrackSource::step_forward(CachedFrame& out, bool& reached_eos) {
    return advance_next(out, reached_eos);
}

// 获取前一帧
Result<void> VideoTrackSource::step_backward(CachedFrame& out) {
    if (!impl_->opened || !impl_->gl) {
        return fail(ErrorCode::InvalidState, "VideoTrackSource: not open");
    }
    const int64_t cursor = impl_->last_returned_pts;
    if (cursor == INT64_MIN || cursor <= 0) {
        // 没有帧返回，或已经到达开始：限制到第一帧 — 没有东西在开始之前。
        return get_frame_at(ClockTime(0), out);
    }
    auto rc = get_frame_at(ClockTime(cursor - 1), out);
    if (rc && out.pts.is_valid() && out.pts.nanoseconds() >= cursor) {
        AVF_WARN(TAG, "[%s] step_backward did not move back: cursor=%lldus got=%lldus",
                 impl_->name.c_str(), (long long)(cursor / 1000),
                 (long long)(out.pts.nanoseconds() / 1000));
    }
    return rc;
}

bool VideoTrackSource::is_forward_primed() const noexcept {
    return impl_ && impl_->forward_primed &&
           impl_->last_returned_pts != INT64_MIN;
}

ClockTime VideoTrackSource::duration() const noexcept { return impl_->duration; }

const std::string& VideoTrackSource::name() const noexcept { return impl_->name; }

bool VideoTrackSource::pool_leases_unique() const noexcept {
    if (!impl_ || !impl_->gl) return true;
    return impl_->gl->all_leases_unique();
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
