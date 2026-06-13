#include "avf/platforms/android/scrub_cache.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <GLES3/gl3.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "avf/core/logger.h"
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

// Per-track cap on resident proxies across all clips. A coarse FIFO bound for
// Slice 1; the global, memory-aware eviction budget is deferred (ADR-0013 open
// questions). At full 1080p RGBA (~8.3MB/frame) 512 proxies is ~4.2GB worst
// case, so callers fill sparsely (~1/s) and short timelines never approach it.
constexpr size_t kDefaultProxyBudget = 512;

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
        int32_t width  = 0;
        int32_t height = 0;
    };

    struct Pending {
        int                  clip_index = 0;
        int64_t              pts_ns     = 0;
        int32_t              width      = 0;
        int32_t              height     = 0;
        std::vector<uint8_t> rgba;        // legacy CPU path (enqueue_proxy)

        // GPU path (enqueue_proxy_texture): downscale src_lease's texture into a
        // proxy. Mutually exclusive with `rgba`.
        std::shared_ptr<TextureLease> src_lease;
        int32_t                       src_width  = 0;
        int32_t                       src_height = 0;
        int32_t                       max_dim    = 0;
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
    bool                    stop_       = false;
    bool                    started_    = false;
    bool                    init_done_  = false;
    bool                    init_ok_    = false;
    bool                    processing_ = false;   // an item is mid-upload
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
    std::deque<Key>                          insert_order;

    // Textures kept alive past eviction until the last holder drops them.
    // Drained on the upload thread only.
    std::deque<std::shared_ptr<TextureLease>> retired;

    size_t budget = kDefaultProxyBudget;

    void run() {
        // "Init ok" now spans both the GL context and the downscale program/FBO,
        // so signal init_done_ only once, after both, to avoid start() observing
        // readiness before the downscale GL exists.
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
            {
                std::unique_lock<std::mutex> lk(cmd_mu);
                cmd_cv.wait(lk, [this] { return stop_ || !queue.empty(); });
                if (stop_ && queue.empty()) break;
                item        = std::move(queue.front());
                queue.pop_front();
                processing_ = true;
            }
            upload(item);
            cleanup_retired();
            {
                std::lock_guard<std::mutex> lk(cmd_mu);
                processing_ = false;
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

    void upload(const Pending& item) {
        if (item.src_lease) { upload_texture(item); return; }
        upload_rgba(item);
    }

    // Legacy CPU path (ADR-0013): RGBA pixels -> GL_TEXTURE_2D.
    void upload_rgba(const Pending& item) {
        if (item.rgba.empty() || item.width <= 0 || item.height <= 0) return;

        uint32_t tex = 0;
        glGenTextures(1, &tex);
        if (!tex) {
            AVF_WARN(TAG, "ScrubCache: glGenTextures failed");
            return;
        }
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, item.width, item.height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, item.rgba.data());
        glBindTexture(GL_TEXTURE_2D, 0);
        // Cross-context publish: the Compositor (a different context in the share
        // group) must observe the completed upload before it samples the texture.
        glFinish();

        auto lease = std::make_shared<TextureLease>(tex, item.pts_ns);
        store_proxy(item.clip_index, item.pts_ns, std::move(lease),
                    item.width, item.height);
    }

    // GPU path (ADR-0014): FBO-downscale an already-decoded full-res 2D texture
    // (in the shared group) into a small proxy. No CPU touch.
    void upload_texture(const Pending& item) {
        if (!item.src_lease || !item.src_lease->tex ||
            item.src_width <= 0 || item.src_height <= 0) {
            return;
        }
        const int32_t md = item.max_dim > 0 ? item.max_dim : 960;
        const int32_t longest = std::max(item.src_width, item.src_height);
        const double  scale = (longest > md) ? (double)md / (double)longest : 1.0;
        const int32_t pw = std::max(2, (int32_t)std::lround(item.src_width  * scale));
        const int32_t ph = std::max(2, (int32_t)std::lround(item.src_height * scale));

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
        // Cross-context publish AND finish sampling the source before its lease
        // is dropped (the source's GlFrameCache may reuse/delete it afterwards).
        glFinish();

        auto lease = std::make_shared<TextureLease>(tex, item.pts_ns);
        store_proxy(item.clip_index, item.pts_ns, std::move(lease), pw, ph);
    }

    // Insert (or replace) the proxy for (clip_index, pts_ns) and evict to budget.
    void store_proxy(int clip_index, int64_t pts_ns,
                     std::shared_ptr<TextureLease> lease, int32_t w, int32_t h) {
        std::lock_guard<std::mutex> lk(map_mu);
        auto& by_pts = proxies[clip_index];
        auto  it     = by_pts.find(pts_ns);
        if (it != by_pts.end()) {
            // Replace an existing proxy at this exact (clip, pts): retire the old
            // texture rather than leaking it. Insert order is unchanged.
            retire_locked(std::move(it->second.lease));
            it->second.lease  = lease;
            it->second.width  = w;
            it->second.height = h;
        } else {
            by_pts.emplace(pts_ns, Entry{lease, w, h});
            insert_order.emplace_back(clip_index, pts_ns);
        }
        evict_locked();
    }

    [[nodiscard]] size_t resident_locked() const {
        size_t n = 0;
        for (const auto& kv : proxies) n += kv.second.size();
        return n;
    }

    // map_mu held.
    void evict_locked() {
        while (resident_locked() > budget && !insert_order.empty()) {
            const Key oldest = insert_order.front();
            insert_order.pop_front();
            auto cit = proxies.find(oldest.first);
            if (cit == proxies.end()) continue;
            auto pit = cit->second.find(oldest.second);
            if (pit == cit->second.end()) continue;
            retire_locked(std::move(pit->second.lease));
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
            insert_order.clear();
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

void ScrubCache::enqueue_proxy(int clip_index, int64_t src_pts_ns,
                               const uint8_t* rgba, int32_t width,
                               int32_t height) {
    if (!rgba || width <= 0 || height <= 0) return;
    Impl::Pending p;
    p.clip_index = clip_index;
    p.pts_ns     = src_pts_ns;
    p.width      = width;
    p.height     = height;
    p.rgba.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
    std::memcpy(p.rgba.data(), rgba, p.rgba.size());
    {
        std::lock_guard<std::mutex> lk(impl_->cmd_mu);
        if (impl_->stop_) return;
        while (impl_->queue.size() >= kMaxPendingUploads) impl_->queue.pop_front();
        impl_->queue.push_back(std::move(p));
    }
    impl_->cmd_cv.notify_all();
}

void ScrubCache::enqueue_proxy_texture(int clip_index, int64_t src_pts_ns,
                                       std::shared_ptr<TextureLease> src_lease,
                                       int32_t src_width, int32_t src_height,
                                       int32_t max_dim) {
    if (!src_lease || !src_lease->tex || src_width <= 0 || src_height <= 0) return;
    Impl::Pending p;
    p.clip_index = clip_index;
    p.pts_ns     = src_pts_ns;
    p.src_lease  = std::move(src_lease);
    p.src_width  = src_width;
    p.src_height = src_height;
    p.max_dim    = max_dim;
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
    return impl_->resident_locked();
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
