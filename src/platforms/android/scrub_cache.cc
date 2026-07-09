#include "avf/platforms/android/scrub_cache.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <GLES3/gl3.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "avf/core/logger.h"
#include "avf/core/scrub_cache_policy.h"
#include "avf/platforms/android/gl_util.h"

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::ScrubCache";

// 2D->2D downscale blit (ADR-0014). The source full-res frame is already a
// right-side-up GL_TEXTURE_2D produced by GlFrameCache's OES->2D pass, so the
// proxy inherits the exact frame's orientation — identity UVs, no flip.
constexpr const char* kBlitVertexShader = R"(#version 300 es
in vec2 a_pos;
in vec2 a_uv;
out vec2 v_uv;
void main() {
    gl_Position = vec4(a_pos, 0.0, 1.0);
    v_uv = a_uv;
}
)";

constexpr const char* kBlitFragShader = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
void main() { frag = texture(u_tex, v_uv); }
)";

// Per-cache byte budget (ADR-0015). 512 MB by default — fits the default Scrub
// Window (±10s @ 100ms ≈ 200 frames at 540×960 RGBA ≈ 400 MB) plus a coarse
// 1-fps layer over a multi-minute track. When the resident size exceeds the
// budget the cache evicts entries whose timeline-pts are FARTHEST from the
// eviction center (distance-from-center, ADR-0015), with insertion sequence
// breaking ties. Set via set_byte_budget(); tweak per workload.
constexpr size_t kDefaultByteBudget = static_cast<size_t>(512) * 1024 * 1024;

// Bound on the not-yet-uploaded queue, so a stalled upload thread can't let the
// producer pin unbounded pixel buffers in memory.
constexpr size_t kMaxPendingUploads = 8;
}  // namespace

struct ScrubCache::Impl {
    // Entry owns the proxy texture's lifetime via a shared lease, mirroring
    // GlFrameCache so a proxy handed to the Compositor stays valid across an
    // eviction (texture is only deleted once no CachedFrame still holds it).
    struct Entry {
        std::shared_ptr<TextureLease> lease;
        int32_t  width  = 0;
        int32_t  height = 0;
        // Insertion sequence — tiebreaker when two resident entries are
        // equidistant from the eviction center. Older (smaller) seq evicts
        // first under tie. Also disambiguates the "no layout set" case where
        // every entry has distance 0 (falls back to FIFO order).
        uint64_t seq    = 0;
        // Cached byte cost (width*height*4). Tracked once at insert so eviction
        // doesn't re-compute over every entry, and so the resident_bytes_ tally
        // stays in lockstep when an entry is replaced.
        size_t   bytes  = 0;
        // Whole-timeline coarse safety grid (ADR-0015 amendment): protected
        // entries evict only after all unprotected (dense) entries.
        bool     protect = false;
    };

    // GPU fill (ADR-0014): downscale src_lease's full-res texture into a
    // small proxy via the FBO program below. The legacy CPU/RGBA path was
    // removed in ADR-0015's cleanup; the cache's only upload path is GPU now.
    struct Pending {
        int                  clip_index = 0;
        int64_t              pts_ns     = 0;
        std::shared_ptr<TextureLease> src_lease;
        int32_t                       src_width  = 0;
        int32_t                       src_height = 0;
        int32_t                       max_dim    = 0;
        bool                          protect    = false;
    };

    using Key = std::pair<int, int64_t>;  // (clip_index, source-pts)

    // --- upload thread + its GL context ------------------------------------
    std::thread       thread;
    GlHeadlessContext ctx;
    void*             egl_display = nullptr;
    void*             egl_share   = nullptr;

    std::mutex              cmd_mu;
    std::condition_variable cmd_cv;
    std::condition_variable ready_cv;
    std::condition_variable drained_cv;   // queue fully processed (flush())
    bool                    stop_           = false;
    bool                    started_        = false;
    bool                    init_done_      = false;
    bool                    init_ok_        = false;
    bool                    processing_     = false;   // an item is mid-upload
    bool                    retired_dirty_  = false;   // wake upload to drain retired
    std::deque<Pending>     queue;

    // --- GPU downscale (ADR-0014), upload-thread context only --------------
    GlQuad   quad_;
    uint32_t program_ = 0;
    int32_t  u_tex_   = -1;
    int32_t  a_pos_   = -1;
    int32_t  a_uv_    = -1;
    uint32_t fbo_     = 0;

    // --- resident proxies (guarded by map_mu) ------------------------------
    // clip_index -> (source-pts ascending -> Entry).
    mutable std::mutex                       map_mu;
    std::map<int, std::map<int64_t, Entry>>  proxies;

    // Textures kept alive past eviction until the last holder drops them.
    // Drained on the upload thread only.
    std::deque<std::shared_ptr<TextureLease>> retired;

    // ADR-0015: distance-from-timeline-center eviction state. The clip-index ↔
    // timeline mapping is supplied once via set_clip_layout(); the eviction
    // center moves with the user (set_eviction_center). When `clip_starts_` is
    // empty, eviction falls back to FIFO via the `seq` tiebreaker.
    size_t                budget_bytes    = kDefaultByteBudget;
    size_t                resident_bytes_ = 0;
    uint64_t              next_seq_       = 0;
    std::vector<int64_t>  clip_starts_;       // timeline-pts of each clip, indexed by clip_index
    std::vector<int64_t>  clip_source_ins_;   // source-pts of each clip's in-point
    std::vector<double>   clip_speeds_;       // per-clip Speed (ADR-0017), 1.0 default
    int64_t               eviction_center_ns_ = 0;

    void run() {
        // 初始化GL上下文和下采样程序/FBO。
        bool ok = ctx.init(egl_display, egl_share);
        if (ok) ok = init_downscale_gl();
        {
            std::lock_guard<std::mutex> lk(cmd_mu);
            init_ok_   = ok;
            init_done_ = true;
        }
        ready_cv.notify_all();
        if (!ok) {
            AVF_ERROR(TAG, "ScrubCache: upload context / downscale GL init failed");
            return;
        }

        for (;;) {
            Pending item;
            bool    have_item = false;
            {
                std::unique_lock<std::mutex> lk(cmd_mu);
                cmd_cv.wait(lk, [this] {
                    // Wake on stop, on a fresh enqueue, OR on a budget change /
                    // explicit retire request: evict_locked() may have moved
                    // proxy textures into `retired` while the queue was empty,
                    // and only this thread can glDeleteTextures them.
                    return stop_ || !queue.empty() || retired_dirty_;
                });
                if (stop_ && queue.empty()) break;
                if (!queue.empty()) {
                    item            = std::move(queue.front());
                    queue.pop_front();
                    processing_     = true;
                    have_item       = true;
                }
                retired_dirty_ = false;
            }
            if (have_item) {
                upload_texture(item);
                // Drop the source-side lease IMMEDIATELY after the FBO blit so
                // the fill source's GlFrameCache pool can reclaim that texture.
                // The local `item` would otherwise keep the lease alive across
                // the next cmd_cv.wait, defeating flush()'s drain guarantee:
                // when a fill thread close()s its source right after flush(),
                // teardown() would see use_count>1 and leak the GL ID. (It's
                // also why the post-fix multi-clip play log still showed
                // "teardown leaked 1 pool" warnings.)
                item.src_lease.reset();
            }
            cleanup_retired();
            {
                std::lock_guard<std::mutex> lk(cmd_mu);
                if (have_item) processing_ = false;
                if (queue.empty()) drained_cv.notify_all();
            }
        }

        teardown_gl();
    }

    // Upload-thread only (context current). Builds the 2D blit program + FBO.
    bool init_downscale_gl() {
        program_ = gl_build_program(kBlitVertexShader, kBlitFragShader);
        if (!program_) {
            AVF_ERROR(TAG, "ScrubCache: downscale program build failed");
            return false;
        }
        u_tex_ = glGetUniformLocation(program_, "u_tex");
        a_pos_ = glGetAttribLocation(program_, "a_pos");
        a_uv_  = glGetAttribLocation(program_, "a_uv");
        if (!quad_.init()) {
            AVF_ERROR(TAG, "ScrubCache: downscale quad init failed");
            return false;
        }
        glGenFramebuffers(1, &fbo_);
        return fbo_ != 0;
    }

    // GPU path (ADR-0014): FBO-downscale an already-decoded full-res 2D texture
    // (in the shared group) into a small proxy. No CPU touch.
    void upload_texture(const Pending& item) {
        if (!item.src_lease || !item.src_lease->tex ||
            item.src_width <= 0 || item.src_height <= 0) {
            return;
        }
        // Downscale geometry lives in core/scrub_cache_policy (host-tested).
        const ProxyDims pd = scrub_proxy_dims(item.src_width, item.src_height,
                                              item.max_dim);
        const int32_t pw = pd.w;
        const int32_t ph = pd.h;

        uint32_t tex = 0;
        glGenTextures(1, &tex);
        if (!tex) {
            AVF_WARN(TAG, "ScrubCache: glGenTextures (proxy) failed");
            return;
        }
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, pw, ph, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
        glBindTexture(GL_TEXTURE_2D, 0);

        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, tex, 0);
        glViewport(0, 0, pw, ph);
        glUseProgram(program_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, item.src_lease->tex);  // shared-group source
        glUniform1i(u_tex_, 0);
        quad_.draw(a_pos_, a_uv_);
        glBindTexture(GL_TEXTURE_2D, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glFinish();

        auto lease = std::make_shared<TextureLease>(tex, item.pts_ns);
        store_proxy(item.clip_index, item.pts_ns, std::move(lease), pw, ph,
                    item.protect);
    }

    // Insert (or replace) the proxy for (clip_index, pts_ns) and evict to budget.
    void store_proxy(int clip_index, int64_t pts_ns,
                     std::shared_ptr<TextureLease> lease, int32_t w, int32_t h,
                     bool protect) {
        const size_t bytes = static_cast<size_t>(std::max(0, w)) *
                             static_cast<size_t>(std::max(0, h)) * 4u;
        std::lock_guard<std::mutex> lk(map_mu);
        auto& by_pts = proxies[clip_index];
        auto  it     = by_pts.find(pts_ns);
        if (it != by_pts.end()) {
            // 替换：旧纹理回收，旧字节计数扣掉，新字节计数加回去；seq 也刷新到最新
            // 这样最新插入的副本不会立刻被距离同分的旧 entry 顶掉。
            retire_locked(std::move(it->second.lease));
            resident_bytes_ -= it->second.bytes;
            it->second.lease  = std::move(lease);
            it->second.width  = w;
            it->second.height = h;
            it->second.bytes  = bytes;
            it->second.seq    = next_seq_++;
            // A protected (coarse) re-enqueue keeps protection; a dense refresh at
            // the same pts must NOT strip an existing coarse proxy's protection.
            it->second.protect = it->second.protect || protect;
            resident_bytes_  += bytes;
        } else {
            Entry e;
            e.lease   = std::move(lease);
            e.width   = w;
            e.height  = h;
            e.bytes   = bytes;
            e.seq     = next_seq_++;
            e.protect = protect;
            by_pts.emplace(pts_ns, std::move(e));
            resident_bytes_ += bytes;
        }
        evict_locked();
    }

    // map_mu held.
    [[nodiscard]] size_t resident_count_locked() const {
        size_t n = 0;
        for (const auto& kv : proxies) n += kv.second.size();
        return n;
    }

    // map_mu held. Maps (clip_index, src_pts) → timeline-pts using the registered
    // clip layout. Returns INT64_MIN when layout is unknown for that clip — the
    // caller treats those entries as distance 0 and they are evicted purely by
    // insertion sequence (FIFO fallback).
    [[nodiscard]] int64_t timeline_pts_locked(int clip_index, int64_t src_pts) const {
        if (clip_index < 0 ||
            static_cast<size_t>(clip_index) >= clip_starts_.size() ||
            clip_starts_.size() != clip_source_ins_.size() ||
            clip_starts_.size() != clip_speeds_.size()) {
            return INT64_MIN;
        }
        // source→timeline through the clip's Speed (ADR-0017): for uniform Speed
        // (M1) timeline_at(src) == (src - in)/speed exactly, so dividing here
        // matches VideoTrack's ClipTimeMap and keeps the dense window and the
        // eviction metric in the SAME timeline coordinate at any Speed.
        // TODO(ADR-0017 M2): a speed CURVE needs the full ClipTimeMap handed to
        // the cache; the single per-clip `speed` here is exact only for uniform.
        return scrub_timeline_pts(src_pts, clip_starts_[clip_index],
                                  clip_source_ins_[clip_index],
                                  clip_speeds_[clip_index]);
    }

    // map_mu held. Distance-from-eviction-center, in ns. Layout-less entries
    // collapse to 0 so the seq tiebreaker (older first) gives FIFO behaviour.
    [[nodiscard]] int64_t distance_locked(int clip_index, int64_t src_pts) const {
        return scrub_eviction_distance(timeline_pts_locked(clip_index, src_pts),
                                       eviction_center_ns_);
    }

    // map_mu held. ADR-0015: while over budget, drop the entry with the
    // greatest |timeline_pts − center|; older insertion seq breaks ties.
    // Sorts a snapshot of entries by (distance desc, seq asc) once per
    // call — O(N log N) over a few hundred entries, only when actually
    // over budget (the steady-state path is a single resident_bytes_ check).
    void evict_locked() {
        if (resident_bytes_ <= budget_bytes) return;
        struct Cand { int clip; int64_t pts; int64_t dist; uint64_t seq; bool protect; };
        std::vector<Cand> cands;
        cands.reserve(resident_count_locked());
        for (const auto& ckv : proxies) {
            for (const auto& pkv : ckv.second) {
                cands.push_back({ckv.first, pkv.first,
                                 distance_locked(ckv.first, pkv.first),
                                 pkv.second.seq, pkv.second.protect});
            }
        }
        // Worst eviction candidate first: unprotected before protected, then
        // largest distance, then smallest seq (ADR-0015 + coarse-protect ranking,
        // core/scrub_cache_policy).
        std::sort(cands.begin(), cands.end(),
                  [](const Cand& a, const Cand& b) {
                      return scrub_evict_before(a.protect, a.dist, a.seq,
                                                b.protect, b.dist, b.seq);
                  });
        for (const auto& c : cands) {
            if (resident_bytes_ <= budget_bytes) break;
            auto cit = proxies.find(c.clip);
            if (cit == proxies.end()) continue;
            auto pit = cit->second.find(c.pts);
            if (pit == cit->second.end()) continue;
            retire_locked(std::move(pit->second.lease));
            resident_bytes_ -= pit->second.bytes;
            cit->second.erase(pit);
            if (cit->second.empty()) proxies.erase(cit);
        }
    }

    // map_mu held. Defers deletion until no CachedFrame still references it.
    void retire_locked(std::shared_ptr<TextureLease> lease) {
        if (lease && lease->tex) retired.push_back(std::move(lease));
    }

    // Upload-thread only (owns the GL context).
    void cleanup_retired() {
        std::deque<std::shared_ptr<TextureLease>> drained;
        {
            std::lock_guard<std::mutex> lk(map_mu);
            auto it = retired.begin();
            while (it != retired.end()) {
                if (!*it || it->use_count() <= 1) {
                    if (*it) drained.push_back(std::move(*it));
                    it = retired.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (auto& lease : drained) {
            if (lease && lease->tex) {
                const uint32_t tex = lease->tex;
                glDeleteTextures(1, &tex);
            }
        }
    }

    // Upload-thread only, at shutdown.
    void teardown_gl() {
        std::deque<std::shared_ptr<TextureLease>> all;
        {
            std::lock_guard<std::mutex> lk(map_mu);
            for (auto& ckv : proxies)
                for (auto& pkv : ckv.second)
                    if (pkv.second.lease) all.push_back(std::move(pkv.second.lease));
            proxies.clear();
            resident_bytes_ = 0;
            for (auto& lease : retired)
                if (lease) all.push_back(std::move(lease));
            retired.clear();
        }
        for (auto& lease : all) {
            if (lease && lease->tex) {
                const uint32_t tex = lease->tex;
                glDeleteTextures(1, &tex);
            }
        }
        if (fbo_)     glDeleteFramebuffers(1, &fbo_);
        quad_.teardown();
        if (program_) glDeleteProgram(program_);
        fbo_ = program_ = 0;
        ctx.teardown();
    }
};

ScrubCache::ScrubCache() : impl_(std::make_unique<Impl>()) {}

ScrubCache::~ScrubCache() { stop(); }

bool ScrubCache::start(void* egl_display, void* egl_share, void* /*egl_config*/) {
    if (impl_->started_) return impl_->init_ok_;
    impl_->egl_display = egl_display;
    impl_->egl_share   = egl_share;
    impl_->stop_       = false;
    impl_->init_done_  = false;
    impl_->init_ok_    = false;
    impl_->thread      = std::thread([impl = impl_.get()] { impl->run(); });
    impl_->started_    = true;

    std::unique_lock<std::mutex> lk(impl_->cmd_mu);
    impl_->ready_cv.wait(lk, [this] { return impl_->init_done_; });
    if (!impl_->init_ok_) {
        lk.unlock();
        stop();
        return false;
    }
    return true;
}

void ScrubCache::stop() {
    if (!impl_->thread.joinable()) {
        impl_->started_ = false;
        return;
    }
    {
        std::lock_guard<std::mutex> lk(impl_->cmd_mu);
        impl_->stop_ = true;
    }
    impl_->cmd_cv.notify_all();
    impl_->drained_cv.notify_all();   // release any flush() waiter
    impl_->thread.join();
    impl_->started_ = false;
}

void ScrubCache::enqueue_proxy_texture(int clip_index, int64_t src_pts_ns,
                                       std::shared_ptr<TextureLease> src_lease,
                                       int32_t src_width, int32_t src_height,
                                       int32_t max_dim, bool protect) {
    if (!src_lease || !src_lease->tex || src_width <= 0 || src_height <= 0) return;
    Impl::Pending p;
    p.clip_index = clip_index;
    p.pts_ns     = src_pts_ns;
    p.src_lease  = std::move(src_lease);
    p.src_width  = src_width;
    p.src_height = src_height;
    p.max_dim    = max_dim;
    p.protect    = protect;
    {
        std::lock_guard<std::mutex> lk(impl_->cmd_mu);
        if (impl_->stop_) return;
        while (impl_->queue.size() >= kMaxPendingUploads) impl_->queue.pop_front();
        impl_->queue.push_back(std::move(p));
    }
    impl_->cmd_cv.notify_all();
}

void ScrubCache::flush() {
    std::unique_lock<std::mutex> lk(impl_->cmd_mu);
    if (!impl_->started_) return;
    impl_->drained_cv.wait(lk, [this] {
        return impl_->stop_ || (impl_->queue.empty() && !impl_->processing_);
    });
}

bool ScrubCache::lookup_directional(int clip_index, int64_t src_pts_ns,
                                    bool prefer_after, CachedFrame& out) const {
    std::lock_guard<std::mutex> lk(impl_->map_mu);
    auto cit = impl_->proxies.find(clip_index);
    if (cit == impl_->proxies.end() || cit->second.empty()) return false;
    const auto& by_pts = cit->second;

    // Resolve the iterator on the preferred side, then fall back to the other.
    auto it = by_pts.end();
    if (prefer_after) {
        // Smallest key >= src_pts_ns; else largest key < src_pts_ns.
        it = by_pts.lower_bound(src_pts_ns);
        if (it == by_pts.end()) it = std::prev(by_pts.end());
    } else {
        // Largest key <= src_pts_ns; else smallest key > src_pts_ns.
        auto up = by_pts.upper_bound(src_pts_ns);
        it = (up == by_pts.begin()) ? up : std::prev(up);
    }
    if (it == by_pts.end()) return false;

    const auto& e = it->second;
    if (!e.lease || !e.lease->tex) return false;
    out.texture       = e.lease->tex;
    out.width         = e.width;
    out.height        = e.height;
    out.pts           = ClockTime(it->first);
    out.black         = false;
    out.texture_lease = e.lease;
    return true;
}

bool ScrubCache::lookup_at_or_before(int clip_index, int64_t src_pts_ns,
                                     CachedFrame& out) const {
    return lookup_directional(clip_index, src_pts_ns, /*prefer_after=*/false, out);
}

size_t ScrubCache::count() const {
    std::lock_guard<std::mutex> lk(impl_->map_mu);
    return impl_->resident_count_locked();
}

void ScrubCache::set_clip_layout(const int64_t* timeline_starts_ns,
                                 const int64_t* source_ins_ns,
                                 const double* speeds,
                                 int32_t num_clips) {
    std::lock_guard<std::mutex> lk(impl_->map_mu);
    if (!timeline_starts_ns || !source_ins_ns || !speeds || num_clips <= 0) {
        impl_->clip_starts_.clear();
        impl_->clip_source_ins_.clear();
        impl_->clip_speeds_.clear();
        return;
    }
    impl_->clip_starts_.assign(timeline_starts_ns, timeline_starts_ns + num_clips);
    impl_->clip_source_ins_.assign(source_ins_ns, source_ins_ns + num_clips);
    impl_->clip_speeds_.assign(speeds, speeds + num_clips);
}

void ScrubCache::set_eviction_center(int64_t center_ns) {
    std::lock_guard<std::mutex> lk(impl_->map_mu);
    impl_->eviction_center_ns_ = center_ns;
    // 不立刻 evict：center 移动很高频，触发 evict 由 store 驱动；当 budget 足够时
    // 一次也不会触发，符合 ADR-0015 的“无淘汰即零拷贝”默认。
}

void ScrubCache::set_byte_budget(std::size_t bytes) {
    bool retired_added = false;
    {
        std::lock_guard<std::mutex> lk(impl_->map_mu);
        impl_->budget_bytes = bytes;
        const size_t before = impl_->retired.size();
        impl_->evict_locked();
        retired_added = impl_->retired.size() > before;
    }
    if (retired_added) {
        // Wake the upload thread so it can glDeleteTextures the retired
        // proxies. Without this nudge, eviction during an idle period (no
        // pending uploads) would defer texture deletion until the next
        // enqueue — fine for correctness, wasteful for memory.
        std::lock_guard<std::mutex> lk(impl_->cmd_mu);
        impl_->retired_dirty_ = true;
        impl_->cmd_cv.notify_all();
    }
}

std::size_t ScrubCache::resident_bytes() const {
    std::lock_guard<std::mutex> lk(impl_->map_mu);
    return impl_->resident_bytes_;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
