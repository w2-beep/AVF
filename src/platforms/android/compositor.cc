#include "avf/platforms/android/compositor.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>

#include "avf/core/logger.h"
#include "avf/platforms/android/android_gl_video_sink.h"  // GLEffect, builtin_effects
#include "avf/platforms/android/gl_util.h"                // shared GL primitives
#include "avf/platforms/android/video_track_pump.h"             // preview decode pumps

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::Compositor";

// --- 2D blit shader (FBO output is RGBA8 GL_TEXTURE_2D) -------------------
// Source frames from each VideoTrack are already RGBA8 GL_TEXTURE_2D (VideoTrackSource
// blits OES into 2D, see GlFrameCache). Here we sample one 2D, multiply by
// per-clip opacity to make a pre-multiplied RGBA, and blend "over" the
// running FBO contents (started from solid black). Track order = z-order:
// later tracks composite on top.
constexpr const char* kCompVertexShader = R"(#version 300 es
in vec2 a_pos;
in vec2 a_uv;
out vec2 v_uv;
void main() {
    gl_Position = vec4(a_pos, 0.0, 1.0);
    v_uv = a_uv;
}
)";

constexpr const char* kCompFragShader = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
uniform float     u_opacity;
void main() {
    vec4 c = texture(u_tex, v_uv);
    frag = vec4(c.rgb * u_opacity, u_opacity);
}
)";

/**
 * 复合器FBO。
 * 将Track的2D纹理复合到FBO中，并提供一个output_texture，用于将复合结果传递给sink。
 */
class CompositorFbo {
public:
    ~CompositorFbo() { teardown(); }

    bool init(void* share_display, void* share_context, void* /*share_config*/,
              int32_t width, int32_t height) {
        if (initialised_) return true;
        if (width <= 0 || height <= 0) {
            AVF_ERROR(TAG, "FBO: invalid size %dx%d", width, height);
            return false;
        }
        out_w_ = width;
        out_h_ = height;

        if (!ctx_.init(share_display, share_context)) return false;

        glGenTextures(1, &out_tex_);
        glBindTexture(GL_TEXTURE_2D, out_tex_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, out_w_, out_h_, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);

        glGenFramebuffers(1, &fbo_);

        program_ = gl_build_program(kCompVertexShader, kCompFragShader);
        if (!program_) return false;
        u_tex_     = glGetUniformLocation(program_, "u_tex");
        u_opacity_ = glGetUniformLocation(program_, "u_opacity");
        a_pos_     = glGetAttribLocation(program_, "a_pos");
        a_uv_      = glGetAttribLocation(program_, "a_uv");

        if (!quad_.init()) return false;

        ctx_.release();

        initialised_ = true;
        AVF_INFO(TAG, "FBO init ok: %dx%d (out_tex=%u)", out_w_, out_h_,
                 (unsigned)out_tex_);
        return true;
    }

    bool ready() const noexcept { return initialised_; }
    uint32_t output_texture() const noexcept { return out_tex_; }
    int output_width()  const noexcept { return out_w_; }
    int output_height() const noexcept { return out_h_; }

    bool make_current() { return ctx_.make_current(); }

    // 开始复合，将FBO绑定到out_tex_，并设置视口为out_w_和out_h_。
    void begin() {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, out_tex_, 0);
        glViewport(0, 0, out_w_, out_h_);

        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    }

    // 复合一个track的RGBA 2D纹理到FBO中，并设置透明度。当透明度接近0时，跳过。
    void blit_2d(uint32_t tex, float opacity) {
        if (!tex || opacity <= 0.0f) return;
        if (opacity > 1.0f) opacity = 1.0f;
        glUseProgram(program_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);
        glUniform1i(u_tex_, 0);
        if (u_opacity_ >= 0) glUniform1f(u_opacity_, opacity);
        quad_.draw(a_pos_, a_uv_);
    }

    // 结束复合，解除FBO绑定，禁用混合，glFlush使得产生的纹理对sink可见。
    void end() {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_BLEND);
        glFlush();
    }

    /**
     * 应用一个内置的效果着色器，将src_tex重新处理，写入一个专用的输出纹理（从不别名输入）。
     */
    uint32_t apply_effect(uint32_t src_tex, const std::string& name,
                          const char* frag) {
        if (!src_tex || !frag) return 0;
        EffectProg* p = get_effect_prog(name, frag);
        if (!p || !p->program) return 0;
        if (!ensure_effect_target()) return 0;

        glBindFramebuffer(GL_FRAMEBUFFER, effect_fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, effect_tex_, 0);
        glViewport(0, 0, out_w_, out_h_);
        glDisable(GL_BLEND);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        glUseProgram(p->program);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, src_tex);
        glUniform1i(p->u_tex, 0);
        quad_.draw(p->a_pos, p->a_uv);

        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glFlush();
        return effect_tex_;
    }

    void teardown() {
        if (!initialised_) return;
        ctx_.make_current();
        if (fbo_)     glDeleteFramebuffers(1, &fbo_);
        quad_.teardown();
        if (program_) glDeleteProgram(program_);
        if (out_tex_) glDeleteTextures(1, &out_tex_);
        for (auto& kv : effect_progs_) {
            if (kv.second.program) glDeleteProgram(kv.second.program);
        }
        effect_progs_.clear();
        if (effect_fbo_) glDeleteFramebuffers(1, &effect_fbo_);
        if (effect_tex_) glDeleteTextures(1, &effect_tex_);
        effect_fbo_ = effect_tex_ = 0;
        fbo_ = program_ = out_tex_ = 0;
        ctx_.teardown();
        initialised_ = false;
    }

private:
    // One linked program per built-in effect name (lazy, cached). All effect
    // fragment shaders share kCompVertexShader and sample sampler2D u_tex.
    struct EffectProg {
        GLuint program = 0;
        GLint  u_tex   = -1;
        GLint  a_pos   = -1;
        GLint  a_uv    = -1;
    };

    EffectProg* get_effect_prog(const std::string& name, const char* frag) {
        auto it = effect_progs_.find(name);
        if (it != effect_progs_.end()) return &it->second;
        GLuint prog = gl_build_program(kCompVertexShader, frag);
        if (!prog) return nullptr;
        EffectProg ep;
        ep.program = prog;
        ep.u_tex   = glGetUniformLocation(prog, "u_tex");
        ep.a_pos   = glGetAttribLocation(prog, "a_pos");
        ep.a_uv    = glGetAttribLocation(prog, "a_uv");
        return &effect_progs_.emplace(name, ep).first->second;
    }

    // Lazily create the effect output texture + FBO, sized to the composite
    // output (out_w_ × out_h_, fixed at init()).
    bool ensure_effect_target() {
        if (effect_fbo_ && effect_tex_) return true;
        glGenTextures(1, &effect_tex_);
        glBindTexture(GL_TEXTURE_2D, effect_tex_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, out_w_, out_h_, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);
        glGenFramebuffers(1, &effect_fbo_);
        return effect_fbo_ != 0 && effect_tex_ != 0;
    }

    std::unordered_map<std::string, EffectProg> effect_progs_;
    GLuint     effect_fbo_ = 0;
    GLuint     effect_tex_ = 0;

    bool              initialised_ = false;
    GlHeadlessContext ctx_;        // shared pbuffer ES3 context (issue 0023)
    GlQuad            quad_;       // shared full-screen quad VBO (issue 0023)
    GLuint     program_ = 0;
    GLint      u_tex_     = -1;
    GLint      u_opacity_ = -1;
    GLint      a_pos_     = -1;
    GLint      a_uv_      = -1;
    GLuint     fbo_     = 0;
    GLuint     out_tex_ = 0;
    int        out_w_   = 0;
    int        out_h_   = 0;
};

}  // namespace

struct Compositor::Impl {
    explicit Impl(std::string n) : name(std::move(n)) {}

    struct PerTrack {
        std::unique_ptr<VideoTrack> track;
        std::unique_ptr<VideoTrackPump> pump;
        CachedFrame                last_frame;
        bool                       has_last = false;
        std::vector<TrackClip> clips;
        std::string            id;
        bool                   synced = false;
    };

    std::string              name;
    std::vector<TrackClip>   clips;        // raw, set_clips stash
    std::vector<std::string> track_order;  // explicit z-order (issue 0016)
    void*                   egl_display = nullptr;
    void*                   egl_share   = nullptr;
    void*                   egl_config  = nullptr;

    // Open Tracks in z-order (index 0 = bottom, back() = top).
    std::vector<PerTrack>           tracks;
    std::unique_ptr<CompositorFbo>  fbo;  // lazy-init on first non-black frame

    // Global Effect Track spans (issue 0017). Applied to the composited frame
    // while timeline-time is inside a span.
    std::vector<EffectSpan>         effect_spans;

    const EffectSpan* active_effect_span(ClockTime t) const noexcept {
        for (const auto& s : effect_spans) {
            if (t >= s.start && t < s.end) return &s;
        }
        return nullptr;
    }

    // 运行当前全局效果（如果有）在刚刚产生的帧上：重新渲染f.texture通过span的效果着色器，并交换效果输出纹理。
    // 当没有span活动、帧是黑色/空或效果名称未知时，不执行任何操作。
    void maybe_apply_effect(CachedFrame& f, ClockTime t) {
        if (effect_spans.empty()) return;
        const EffectSpan* s = active_effect_span(t);
        if (!s) return;
        if (f.black || f.texture == 0 || f.width <= 0 || f.height <= 0) return;
        const GLEffect* e = nullptr;
        for (const auto& be : builtin_effects()) {
            if (s->effect == be.name) { e = &be; break; }
        }
        if (!e) return;
        if (!fbo || !fbo->ready()) {
            std::vector<CachedFrame> one{f};
            if (!ensure_fbo(one)) return;
        }
        if (!fbo->make_current()) return;
        uint32_t out = fbo->apply_effect(f.texture, s->effect, e->fragment_shader);
        if (out) {
            f.texture = out;
            f.black   = false;
        }
    }

    int top_idx() const noexcept {
        return tracks.empty() ? -1 : static_cast<int>(tracks.size()) - 1;
    }

    float opacity_at(int track_idx, ClockTime t) const noexcept {
        if (track_idx < 0 || track_idx >= (int)tracks.size()) return 0.0f;
        const auto& cs = tracks[track_idx].clips;
        for (const auto& c : cs) {
            const ClockTime end = c.timeline_start +
                (c.source_out.is_valid() ? (c.source_out - c.source_in)
                                         : ClockTime(0));
            if (t >= c.timeline_start && t < end) {
                float o = c.opacity;
                if (o < 0.0f) o = 0.0f;
                if (o > 1.0f) o = 1.0f;
                return o;
            }
        }
        return 0.0f;
    }

    // 确保FBO已初始化，并返回是否成功。
    bool ensure_fbo(const std::vector<CachedFrame>& frames) {
        if (fbo && fbo->ready()) return true;
        int w = 0, h = 0;
        // Prefer the top track for canonical output size.
        for (auto it = frames.rbegin(); it != frames.rend(); ++it) {
            if (!it->black && it->width > 0 && it->height > 0) {
                w = it->width;
                h = it->height;
                break;
            }
        }
        if (w <= 0 || h <= 0) return false;  // all black — caller will short-circuit
        fbo = std::make_unique<CompositorFbo>();
        if (!fbo->init(egl_display, egl_share, egl_config, w, h)) {
            fbo.reset();
            return false;
        }
        return true;
    }

    // 复合N>=2帧到FBO中（底部向上混合），并将结果标记到`out`中，使用顶部track的PTS。
    // 如果没有任何track贡献（所有黑色），则返回false——调用者回退到顶部帧作为is，以便sink看到一个黑色 scrub。
    bool composite(const std::vector<CachedFrame>& frames,
                   ClockTime tl_time, CachedFrame& out) {
        if (!ensure_fbo(frames)) return false;
        if (!fbo->make_current()) return false;
        fbo->begin();
        bool any_drawn = false;
        for (size_t i = 0; i < frames.size(); ++i) {
            const auto& f = frames[i];
            if (f.black || f.texture == 0) continue;
            const float a = opacity_at((int)i, tl_time);
            if (a <= 0.0f) continue;
            fbo->blit_2d(f.texture, a);
            any_drawn = true;
        }
        fbo->end();
        if (!any_drawn) return false;
        out.texture = fbo->output_texture();
        out.width   = fbo->output_width();
        out.height  = fbo->output_height();
        out.pts     = frames.back().pts;  // top track drives the timeline
        out.black   = false;
        return true;
    }
};

Compositor::Compositor(std::string name)
    : impl_(std::make_unique<Impl>(std::move(name))) {}

Compositor::~Compositor() { close(); }

void Compositor::set_clips(std::vector<TrackClip> clips) {
    impl_->clips = std::move(clips);
}

void Compositor::set_track_order(std::vector<std::string> order) {
    impl_->track_order = std::move(order);
}

void Compositor::set_effect_spans(std::vector<EffectSpan> spans) {
    impl_->effect_spans = std::move(spans);
}

void Compositor::set_shared_egl_context(void* display, void* share_context,
                                        void* config) noexcept {
    impl_->egl_display = display;
    impl_->egl_share   = share_context;
    impl_->egl_config  = config;
}

Result<void> Compositor::open() {
    if (!impl_->tracks.empty()) return ok();  // idempotent
    if (impl_->clips.empty()) {
        return fail(ErrorCode::InvalidState, "Compositor: no clips");
    }

    auto norm = [](const std::string& id) {
        return id.empty() ? std::string("track-0") : id;
    };
    std::vector<std::string>                                 first_seen;
    std::unordered_map<std::string, std::vector<TrackClip>>  buckets;
    for (const auto& c : impl_->clips) {
        const std::string id = norm(c.track_id);
        if (!buckets.count(id)) first_seen.push_back(id);
        buckets[id].push_back(c);
    }

    std::vector<std::string> order;
    if (!impl_->track_order.empty()) {
        for (const auto& raw : impl_->track_order) {
            const std::string id = norm(raw);
            if (buckets.count(id) &&
                std::find(order.begin(), order.end(), id) == order.end()) {
                order.push_back(id);
            }
        }
        for (const auto& id : first_seen) {
            if (std::find(order.begin(), order.end(), id) == order.end()) {
                order.push_back(id);
            }
        }
    } else {
        order = first_seen;
    }

    impl_->tracks.reserve(order.size());
    for (size_t i = 0; i < order.size(); ++i) {
        const auto& id = order[i];
        Impl::PerTrack pt;
        pt.id    = id;
        pt.clips = buckets[id];  // copy; VideoTrack::set_clips will move
        std::sort(pt.clips.begin(), pt.clips.end(),
                  [](const TrackClip& a, const TrackClip& b) {
                      return a.timeline_start < b.timeline_start;
                  });
        pt.track = std::make_unique<VideoTrack>(impl_->name + ".track" +
                                           std::to_string(i) + "[" + id + "]");
        pt.track->set_clips(buckets[id]);
        pt.track->set_shared_egl_context(impl_->egl_display, impl_->egl_share,
                                         impl_->egl_config);
        if (auto rc = pt.track->open(); !rc) {
            AVF_ERROR(TAG, "[%s] track[%zu/%s] open failed: %s",
                      impl_->name.c_str(), i, id.c_str(),
                      rc.error().message().c_str());
            // Roll back: close anything we already opened so the Compositor
            // stays consistent (caller can retry / tear down cleanly).
            for (auto& t : impl_->tracks) {
                if (t.track) t.track->close();
            }
            impl_->tracks.clear();
            return rc;
        }
        impl_->tracks.push_back(std::move(pt));
    }
    AVF_INFO(TAG, "[%s] open: %zu track(s) over %zu clip(s)",
             impl_->name.c_str(), impl_->tracks.size(), impl_->clips.size());
    return ok();
}

void Compositor::close() {
    for (auto& t : impl_->tracks) {
        if (t.pump)  t.pump->stop();   // joins the decode thread, closes the VideoTrack
        if (t.track) t.track->close();
    }
    impl_->tracks.clear();
    if (impl_->fbo) {
        impl_->fbo->teardown();
        impl_->fbo.reset();
    }
}

// ---- Pull-tree -----------------------------------------------------------

Result<void> Compositor::get_frame_at(ClockTime timeline_time, CachedFrame& out) {
    if (impl_->tracks.empty()) {
        return fail(ErrorCode::InvalidState, "Compositor: not open");
    }
    if (impl_->tracks.size() == 1) {
        auto rc = impl_->tracks.front().track->get_frame_at(timeline_time, out);
        if (rc) impl_->maybe_apply_effect(out, timeline_time);
        return rc;
    }
    // Multi-track: pull every track at T, then composite bottom-up.
    std::vector<CachedFrame> frames(impl_->tracks.size());
    for (size_t i = 0; i < impl_->tracks.size(); ++i) {
        if (auto rc = impl_->tracks[i].track->get_frame_at(timeline_time,
                                                           frames[i]); !rc) {
            AVF_ERROR(TAG, "[%s] track[%zu] get_frame_at failed: %s",
                      impl_->name.c_str(), i, rc.error().message().c_str());
            return rc;
        }
        // Random access leaves each track's decode cursor at T, so the next
        // advance_next() can continue sequentially (no per-frame re-seek).
        impl_->tracks[i].synced = true;
    }
    if (!impl_->composite(frames, timeline_time, out)) {
        // All tracks black at T — present a black scrub stamped at T.
        out.texture = 0;
        out.width   = 0;
        out.height  = 0;
        out.pts     = timeline_time;
        out.black   = true;
    }
    impl_->maybe_apply_effect(out, timeline_time);
    return ok();
}

Result<void> Compositor::advance_next(CachedFrame& out, bool& reached_eos) {
    if (impl_->tracks.empty()) {
        return fail(ErrorCode::InvalidState, "Compositor: not open");
    }
    if (impl_->tracks.size() == 1) {
        auto rc = impl_->tracks.front().track->advance_next(out, reached_eos);
        if (rc) impl_->maybe_apply_effect(out, out.pts);
        return rc;
    }

    reached_eos = false;
    std::vector<CachedFrame> frames(impl_->tracks.size());
    bool top_eos = false;
    if (auto rc = impl_->tracks.back().track->advance_next(frames.back(),
                                                           top_eos); !rc) {
        return rc;
    }
    impl_->tracks.back().synced = true;
    bool all_eos = top_eos;
    const ClockTime tl   = frames.back().pts;
    const int64_t tl_ns  = tl.is_valid() ? tl.nanoseconds() : INT64_MIN;

    // 同步容差，允许较低track与顶部track的PTS相差不超过1帧。
    constexpr int64_t kSyncToleranceNs = 40'000'000LL;  // ~1 frame @ 25fps
    for (size_t i = 0; i + 1 < impl_->tracks.size(); ++i) {
        auto& pt = impl_->tracks[i];
        bool got = false;
        if (pt.synced && tl_ns != INT64_MIN) {
            bool        eos_i = false;
            CachedFrame nf;
            if (auto rc = pt.track->advance_next(nf, eos_i); rc) {
                const int64_t got_ns =
                    nf.pts.is_valid() ? nf.pts.nanoseconds() : INT64_MIN;
                const int64_t drift =
                    got_ns == INT64_MIN ? INT64_MAX
                    : (got_ns >= tl_ns ? got_ns - tl_ns : tl_ns - got_ns);
                if (drift <= kSyncToleranceNs) {
                    frames[i] = nf;
                    got       = true;
                }
                // else: drifted out of lock-step → re-snap below.
            }
        }
        if (!got) {
            if (auto rc = pt.track->get_frame_at(tl, frames[i]); !rc) return rc;
            pt.synced = true;
        }
        if (!frames[i].black) all_eos = false;
    }
    if (!impl_->composite(frames, tl, out)) {
        out.texture = 0;
        out.width   = 0;
        out.height  = 0;
        out.pts     = tl;
        out.black   = true;
    }
    impl_->maybe_apply_effect(out, tl);
    reached_eos = all_eos;
    return ok();
}

Result<void> Compositor::step_forward(CachedFrame& out, bool& reached_eos) {
    if (impl_->tracks.empty()) {
        return fail(ErrorCode::InvalidState, "Compositor: not open");
    }
    if (impl_->tracks.size() == 1) {
        auto rc = impl_->tracks.front().track->step_forward(out, reached_eos);
        if (rc) impl_->maybe_apply_effect(out, out.pts);
        return rc;
    }
    reached_eos = false;
    std::vector<CachedFrame> frames(impl_->tracks.size());
    bool top_eos = false;
    if (auto rc = impl_->tracks.back().track->step_forward(frames.back(),
                                                           top_eos); !rc) {
        return rc;
    }
    const ClockTime tl = frames.back().pts;
    for (size_t i = 0; i + 1 < impl_->tracks.size(); ++i) {
        if (auto rc = impl_->tracks[i].track->get_frame_at(tl, frames[i]); !rc)
            return rc;
    }
    if (!impl_->composite(frames, tl, out)) {
        out.texture = 0;
        out.width   = 0;
        out.height  = 0;
        out.pts     = tl;
        out.black   = true;
    }
    impl_->maybe_apply_effect(out, tl);
    reached_eos = top_eos;
    return ok();
}

Result<void> Compositor::step_backward(CachedFrame& out) {
    if (impl_->tracks.empty()) {
        return fail(ErrorCode::InvalidState, "Compositor: not open");
    }
    if (impl_->tracks.size() == 1) {
        auto rc = impl_->tracks.front().track->step_backward(out);
        if (rc) impl_->maybe_apply_effect(out, out.pts);
        return rc;
    }
    std::vector<CachedFrame> frames(impl_->tracks.size());
    if (auto rc = impl_->tracks.back().track->step_backward(frames.back()); !rc)
        return rc;
    const ClockTime tl = frames.back().pts;
    for (size_t i = 0; i + 1 < impl_->tracks.size(); ++i) {
        if (auto rc = impl_->tracks[i].track->get_frame_at(tl, frames[i]); !rc)
            return rc;
    }
    if (!impl_->composite(frames, tl, out)) {
        out.texture = 0;
        out.width   = 0;
        out.height  = 0;
        out.pts     = tl;
        out.black   = true;
    }
    impl_->maybe_apply_effect(out, tl);
    return ok();
}

// ---- Preview decode-ahead pumps (ADR-0011) -------------------------------

Result<void> Compositor::start_pumps() {
    if (impl_->tracks.empty()) {
        return fail(ErrorCode::InvalidState, "Compositor: not open");
    }
    if (impl_->tracks.front().pump) return ok();  // idempotent
    for (size_t i = 0; i < impl_->tracks.size(); ++i) {
        auto& pt = impl_->tracks[i];
        if (!pt.track) {
            return fail(ErrorCode::InvalidState, "Compositor: track already moved");
        }
        pt.pump = std::make_unique<VideoTrackPump>(
            std::move(pt.track),
            impl_->name + ".pump" + std::to_string(i) + "[" + pt.id + "]");
        if (auto rc = pt.pump->start(); !rc) {
            AVF_ERROR(TAG, "[%s] pump[%zu/%s] start failed: %s",
                      impl_->name.c_str(), i, pt.id.c_str(),
                      rc.error().message().c_str());
            // Roll back the pumps we already started.
            for (auto& t : impl_->tracks) {
                if (t.pump) t.pump->stop();
                t.pump.reset();
            }
            return rc;
        }
    }
    AVF_INFO(TAG, "[%s] pumps started: %zu", impl_->name.c_str(),
             impl_->tracks.size());
    return ok();
}

bool Compositor::pumps_active() const noexcept {
    return !impl_->tracks.empty() && impl_->tracks.front().pump != nullptr;
}

void Compositor::play() {
    for (auto& t : impl_->tracks) if (t.pump) t.pump->play();
}

void Compositor::pause() {
    for (auto& t : impl_->tracks) if (t.pump) t.pump->pause();
}

void Compositor::seek(ClockTime t) {
    for (auto& pt : impl_->tracks) {
        if (!pt.pump) continue;
        pt.pump->set_playhead(t);
        pt.pump->seek(t);
        // Invalidate hold-last so a stale frame from before the seek can't show.
        pt.has_last = false;
    }
}

bool Compositor::wait_pumps_ready(int timeout_ms) {
    bool all = true;
    for (auto& t : impl_->tracks) {
        if (t.pump) all = t.pump->wait_ready(timeout_ms) && all;
    }
    return all;
}

void Compositor::set_playhead(ClockTime t) {
    for (auto& pt : impl_->tracks) if (pt.pump) pt.pump->set_playhead(t);
}

Result<void> Compositor::sample_composite(ClockTime t, CachedFrame& out,
                                          bool& all_eos) {
    if (!pumps_active()) {
        return fail(ErrorCode::InvalidState, "Compositor: pumps not started");
    }
    all_eos = true;
    std::vector<CachedFrame> frames(impl_->tracks.size());
    for (size_t i = 0; i < impl_->tracks.size(); ++i) {
        auto& pt = impl_->tracks[i];
        CachedFrame f;
        if (pt.pump->sample(t, f)) {
            pt.last_frame = f;
            pt.has_last   = true;
            frames[i]     = f;
        } else if (pt.has_last) {
            frames[i] = pt.last_frame;     // hold-last on underrun
        } else {
            // Cold: nothing decoded yet → black contribution at t.
            frames[i].texture = 0;
            frames[i].width = frames[i].height = 0;
            frames[i].pts   = t;
            frames[i].black = true;
        }
        if (!pt.pump->reached_eos()) all_eos = false;
    }

    if (impl_->tracks.size() == 1) {
        out = frames[0];
        out.pts = t;
    } else if (!impl_->composite(frames, t, out)) {
        out.texture = 0;
        out.width   = 0;
        out.height  = 0;
        out.pts     = t;
        out.black   = true;
    } else {
        out.pts = t;  // tick time drives the timeline, not the sampled frame pts
    }
    impl_->maybe_apply_effect(out, t);
    return ok();
}

ClockTime Compositor::duration() const noexcept {
    ClockTime d{0};
    bool any = false;
    for (const auto& t : impl_->tracks) {
        const ClockTime td = t.pump ? t.pump->duration()
                           : (t.track ? t.track->duration() : kClockTimeNone);
        if (td.is_valid() && td > d) { d = td; any = true; }
    }
    return any ? d : kClockTimeNone;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
