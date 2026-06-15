#include "avf/platforms/android/compositor.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include <algorithm>
#include <chrono>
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

    // Re-enter the compositing FB binding: rebind out_tex_ as the colour
    // attachment, restore viewport and blend state. Used both at the start of
    // a composite (begin() chains to this then clears) and to RESUME
    // compositing after an apply_effect() bounced the FB binding to
    // effect_fbo_ — see Compositor::Impl::apply_track_scoped_effect (issue
    // 0018), which interleaves per-track effect passes between blits.
    void bind_for_blend() {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, out_tex_, 0);
        glViewport(0, 0, out_w_, out_h_);
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    }

    // 开始复合，将FBO绑定到out_tex_，并设置视口为out_w_和out_h_。
    void begin() {
        bind_for_blend();
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }

    // 复合一个track的RGBA 2D纹理到FBO中，并设置透明度。当透明度接近0时，跳过。
    // 0024 后:dst_rect 决定纹理画进 FBO 的子矩形(归一化 [0..1]、UI 顶左
    // 原点、y 向下)。{0,0,1,1} = 全屏、与 0024 之前的行为完全一致。
    // 以 glViewport 子矩形 + 不变的全屏 quad 实现:简单、无 shader 改动,
    // 且能与现有的 GL_BLEND(SRC_ALPHA / ONE_MINUS_SRC_ALPHA)对接 ——
    // 子矩形外的像素保留之前(底层 track 已 blit 的)内容。
    void blit_2d_to_rect(uint32_t tex, float opacity,
                         float dst_x, float dst_y, float dst_w, float dst_h) {
        if (!tex || opacity <= 0.0f) return;
        if (opacity > 1.0f) opacity = 1.0f;

        // Defensive clamp: a malformed rect should be a no-op rather than
        // a GL error 50ms later inside drawArrays.
        if (dst_w <= 0.0f || dst_h <= 0.0f) return;
        if (dst_x < 0.0f) { dst_w += dst_x; dst_x = 0.0f; }
        if (dst_y < 0.0f) { dst_h += dst_y; dst_y = 0.0f; }
        if (dst_x + dst_w > 1.0f) dst_w = 1.0f - dst_x;
        if (dst_y + dst_h > 1.0f) dst_h = 1.0f - dst_y;
        if (dst_w <= 0.0f || dst_h <= 0.0f) return;

        const bool is_full = (dst_x == 0.0f && dst_y == 0.0f &&
                              dst_w == 1.0f && dst_h == 1.0f);
        if (!is_full) {
            // GL viewport origin is bottom-left; the public API uses top-left
            // origin (UI / CapCut convention). Flip y.
            const int vx = static_cast<int>(dst_x * out_w_ + 0.5f);
            const int vw = static_cast<int>(dst_w * out_w_ + 0.5f);
            const int vh = static_cast<int>(dst_h * out_h_ + 0.5f);
            const int vy = static_cast<int>(out_h_ - (dst_y * out_h_) - vh + 0.5f);
            glViewport(vx, vy, vw, vh);
        }
        glUseProgram(program_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);
        glUniform1i(u_tex_, 0);
        if (u_opacity_ >= 0) glUniform1f(u_opacity_, opacity);
        quad_.draw(a_pos_, a_uv_);
        if (!is_full) {
            // Restore the full-FBO viewport so the next blit / effect pass
            // / accumulator clear behaves as before.
            glViewport(0, 0, out_w_, out_h_);
        }
    }

    // Backwards-compatible full-screen blit. Equivalent to
    // blit_2d_to_rect(tex, opacity, 0, 0, 1, 1); kept as a thin wrapper to
    // minimise churn in callers that don't care about positioning.
    void blit_2d(uint32_t tex, float opacity) {
        blit_2d_to_rect(tex, opacity, 0.0f, 0.0f, 1.0f, 1.0f);
    }

    // 结束复合，解除FBO绑定，禁用混合，glFlush使得产生的纹理对sink可见。
    void end() {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_BLEND);
        glFlush();
    }

    /**
     * 把 Effect Definition `def` 的着色器跑在 src_tex 上,把结果写到专用的
     * effect_tex_(永远不别名输入)。如果 inst 提供了 param 覆盖,逐项 bind;
     * 否则用 def 的默认值(issue 0019 / ADR-0012)。
     */
    uint32_t apply_effect(uint32_t src_tex, const GLEffect& def,
                          const EffectInstance& inst) {
        if (!src_tex || !def.fragment_shader) return 0;
        EffectProg* p = get_effect_prog(def);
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
        for (size_t i = 0; i < def.params.size(); ++i) {
            const GLint loc = (i < p->param_locations.size())
                                  ? p->param_locations[i] : -1;
            if (loc < 0) continue;
            const auto it = inst.params.find(def.params[i].name);
            const ParamValue& pv = (it != inst.params.end())
                                       ? it->second
                                       : def.params[i].default_value;
            gl_set_uniform(loc, pv);
        }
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
    // `param_locations` is parallel to GLEffect::params (issue 0019),
    // resolved once at link time so the per-frame bind in apply_effect avoids
    // glGetUniformLocation calls.
    struct EffectProg {
        GLuint              program = 0;
        GLint               u_tex   = -1;
        GLint               a_pos   = -1;
        GLint               a_uv    = -1;
        std::vector<GLint>  param_locations;
    };

    EffectProg* get_effect_prog(const GLEffect& def) {
        auto it = effect_progs_.find(def.name);
        if (it != effect_progs_.end()) return &it->second;
        GLuint prog = gl_build_program(kCompVertexShader, def.fragment_shader);
        if (!prog) return nullptr;
        EffectProg ep;
        ep.program = prog;
        ep.u_tex   = glGetUniformLocation(prog, "u_tex");
        ep.a_pos   = glGetAttribLocation(prog, "a_pos");
        ep.a_uv    = glGetAttribLocation(prog, "a_uv");
        ep.param_locations.reserve(def.params.size());
        for (const auto& d : def.params) {
            ep.param_locations.push_back(
                glGetUniformLocation(prog, d.name));
        }
        return &effect_progs_.emplace(def.name, std::move(ep)).first->second;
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

    // Scrub direction (ADR-0013): updated on every seek() so the Proxy Frame
    // fallback can pick the frame on the trailing side of the drag — at-or-
    // before going forward, at-or-after going backward — so the proxy→exact
    // convergence nudges WITH the drag and never feels like a reversal.
    int64_t scrub_last_seek_ns = INT64_MIN;
    bool    scrub_prefer_after = false;  // true = backward drag

    // Forwarded to every pump in start_pumps so the editor's timeline worker
    // can wake on a late exact decode (R2 in ADR-0013) and converge proxy →
    // exact in place during paused interactive seek.
    std::function<void()>           frame_ready_cb;

    // Scrub Window state (ADR-0015). The Compositor is the single owner of
    // the timeline-time window state and fans it out to each VideoTrack on
    // start_pumps and on every setter. Defaults match VideoTrack's so a
    // pre-start_pumps configuration does not regress when the pumps come up.
    int64_t  scrub_center_tl_ns      = 0;
    int64_t  scrub_dense_span_ns     = 10'000'000'000LL;
    int64_t  scrub_dense_interval_ns = 100'000'000LL;
    int64_t  scrub_coarse_interval_ns = 1'000'000'000LL;
    std::size_t scrub_byte_budget     = static_cast<std::size_t>(512) * 1024 * 1024;
    // Fill activity gate (B-strict, ADR-0015): true = paused/track-just-opened
    // (run the sweep), false = playing (close fill source). Pumps start
    // PAUSED, so default true matches the post-start_pumps state.
    bool     scrub_fill_active        = true;
    // Latest playhead reported by set_playhead, in timeline-ns. Tracked here
    // (and not just forwarded to the pumps) so pause() can snap the Scrub
    // Window center onto the live playhead — otherwise a play 0s → 60s →
    // pause sequence would cache around the last seek (0s) rather than
    // around where the user actually stopped (60s).
    int64_t  playhead_tl_ns           = 0;

    // Global Effect Track spans (issue 0017). Applied to the composited frame
    // while timeline-time is inside a span.
    std::vector<EffectSpan>         effect_spans;

    // Find the first ACTIVE effect span at timeline-time `t` whose target
    // track id matches `target_track_id` (empty = global scope, ADR-0010 /
    // issue 0018). Returns nullptr if no span matches.
    const EffectSpan* active_effect_span_for(ClockTime t,
                                              const std::string& target_track_id)
        const noexcept {
        for (const auto& s : effect_spans) {
            if (s.target_track_id != target_track_id) continue;
            if (t >= s.start && t < s.end) return &s;
        }
        return nullptr;
    }

    // Re-process `f` through the active Effect Track span at timeline-time
    // `t` whose scope matches `target_track_id` (issue 0017 / 0018):
    //   - target_track_id == ""        → look for the global span.
    //   - target_track_id == "<tid>"   → look for a track:<tid> span.
    //
    // Used from the OUTSIDE-COMPOSITE call sites (single-track fast path,
    // multi-track post-composite global pass). Inside the multi-track
    // composite loop the per-track pass uses apply_track_scoped_effect()
    // instead, which skips ensure_fbo/make_current because composite()
    // already established them.
    //
    // No-op if there's no matching span, the frame is black/empty, or the
    // effect name is unknown.
    void maybe_apply_effect(CachedFrame& f, ClockTime t,
                            const std::string& target_track_id = "") {
        if (effect_spans.empty()) return;
        const EffectSpan* s = active_effect_span_for(t, target_track_id);
        if (!s) return;
        if (f.black || f.texture == 0 || f.width <= 0 || f.height <= 0) return;
        const GLEffect* e = nullptr;
        for (const auto& be : builtin_effects()) {
            if (s->effect.name == be.name) { e = &be; break; }
        }
        if (!e) return;
        if (!fbo || !fbo->ready()) {
            std::vector<CachedFrame> one{f};
            if (!ensure_fbo(one)) return;
        }
        if (!fbo->make_current()) return;
        uint32_t out = fbo->apply_effect(f.texture, *e, s->effect);
        if (out) {
            f.texture = out;
            f.black   = false;
        }
    }

    // Single-track post-pull effects (issue 0017 / 0018 fast path). The
    // single-track shortcut bypasses composite() entirely (no FBO blends
    // needed for one source), so the per-track Effect Track scope has to be
    // applied here too — otherwise a track:<id> span on the only track would
    // silently be a pass-through. Apply the track-scoped span first (mirrors
    // the multi-track order: per-track-then-global), then the global span.
    void apply_effects_single_track(CachedFrame& f, ClockTime t) {
        if (effect_spans.empty()) return;
        if (!tracks.empty()) {
            maybe_apply_effect(f, t, tracks.front().id);
        }
        maybe_apply_effect(f, t, /*target=*/"");
    }

    // Per-track effect pass (issue 0018, ADR-0010 `track:<id>` scope). Run
    // the active track-scoped effect span (if any) on `f` BEFORE it is blit
    // into the composite accumulator. Mutates f.texture in place to point at
    // the effect output (`effect_tex_`); the caller must NOT cache the
    // texture across iterations because the next per-track apply will
    // overwrite it.
    //
    // Returns true if an effect was applied (so the caller can re-bind the
    // composite FBO state via bind_for_blend before the next blit). False on
    // no-op — frame is black, no matching span, unknown effect name, etc.
    //
    // 0018 deliberately picks the FIRST matching span; stacking multiple
    // track-scoped effects on one track within one timeline-time would need
    // a ping-pong texture pair, which is a future increment.
    bool apply_track_scoped_effect(CachedFrame& f, ClockTime t,
                                    const std::string& track_id) {
        if (effect_spans.empty()) return false;
        if (f.black || f.texture == 0 || f.width <= 0 || f.height <= 0) {
            return false;
        }
        const EffectSpan* s = active_effect_span_for(t, track_id);
        if (!s) return false;
        const GLEffect* e = nullptr;
        for (const auto& be : builtin_effects()) {
            if (s->effect.name == be.name) { e = &be; break; }
        }
        if (!e) return false;
        if (!fbo || !fbo->ready()) return false;  // composite() guarantees this
        const uint32_t out = fbo->apply_effect(f.texture, *e, s->effect);
        if (!out) return false;
        f.texture = out;
        f.black   = false;
        return true;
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

    // Active clip's dst_rect on `track_idx` at timeline-time `t` (issue 0024).
    // Mirrors opacity_at: walks the track's clips to find the one covering
    // `t` and returns its destination rectangle. Defaults to full-screen when
    // no clip is active or the rect is malformed — keeping pre-0024 callers
    // visually identical. Output is the four floats {x, y, w, h} via output
    // params (cheaper than returning a struct, easier to extend later).
    void dst_rect_at(int track_idx, ClockTime t,
                     float& x, float& y, float& w, float& h) const noexcept {
        x = 0.0f; y = 0.0f; w = 1.0f; h = 1.0f;
        if (track_idx < 0 || track_idx >= (int)tracks.size()) return;
        const auto& cs = tracks[track_idx].clips;
        for (const auto& c : cs) {
            const ClockTime end = c.timeline_start +
                (c.source_out.is_valid() ? (c.source_out - c.source_in)
                                         : ClockTime(0));
            if (t >= c.timeline_start && t < end) {
                x = c.dst_x; y = c.dst_y; w = c.dst_w; h = c.dst_h;
                return;
            }
        }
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
    //
    // `frames` is index-aligned with `tracks` (caller — Compositor::pull_frame
    // — guarantees the order). For each non-black frame we may apply a
    // track-scoped Effect Track span (issue 0018, ADR-0010) BEFORE blit so
    // the effect lands on that track's picture only; the global span (if
    // any) runs later in maybe_apply_effect on the final composite.
    bool composite(const std::vector<CachedFrame>& frames,
                   ClockTime tl_time, CachedFrame& out) {
        if (!ensure_fbo(frames)) return false;
        if (!fbo->make_current()) return false;
        fbo->begin();
        bool any_drawn = false;
        for (size_t i = 0; i < frames.size(); ++i) {
            CachedFrame f = frames[i];   // mutable copy: per-track effect may swap textures
            if (f.black || f.texture == 0) continue;
            const float a = opacity_at((int)i, tl_time);
            if (a <= 0.0f) continue;
            const std::string& tid = (i < tracks.size()) ? tracks[i].id
                                                          : std::string{};
            if (!tid.empty() && apply_track_scoped_effect(f, tl_time, tid)) {
                // apply_effect bounced the FB binding to effect_fbo_; restore
                // the composite FB + viewport + blend without clearing.
                fbo->bind_for_blend();
            }
            // Per-clip destination rect (issue 0024). Track-scoped effects
            // already wrote into a full-FBO-sized effect_tex_, so the rect
            // sub-window draw still reads the entire post-effect picture and
            // shrinks/positions it into the rect — effect first, then layout.
            float dx, dy, dw, dh;
            dst_rect_at((int)i, tl_time, dx, dy, dw, dh);
            fbo->blit_2d_to_rect(f.texture, a, dx, dy, dw, dh);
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
        if (rc) impl_->apply_effects_single_track(out, timeline_time);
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
        if (rc) impl_->apply_effects_single_track(out, out.pts);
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
        if (rc) impl_->apply_effects_single_track(out, out.pts);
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
        if (rc) impl_->apply_effects_single_track(out, out.pts);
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
        // Wire R2 frame-ready notification BEFORE start so the editor catches
        // the very first preview frame published after start_pumps too.
        if (impl_->frame_ready_cb) {
            pt.pump->set_frame_ready_callback(impl_->frame_ready_cb);
        }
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
        // Replay the cached Scrub Window state to the freshly-started pump
        // (ADR-0015). Idempotent — VideoTrack::open() already pushed the
        // defaults, this updates them if the editor configured anything
        // before start_pumps.
        pt.pump->set_scrub_byte_budget(impl_->scrub_byte_budget);
        pt.pump->set_scrub_geometry(impl_->scrub_dense_span_ns,
                                    impl_->scrub_dense_interval_ns,
                                    impl_->scrub_coarse_interval_ns);
        pt.pump->set_scrub_center(ClockTime{impl_->scrub_center_tl_ns});
        pt.pump->set_scrub_fill_active(impl_->scrub_fill_active);
    }
    AVF_INFO(TAG, "[%s] pumps started: %zu", impl_->name.c_str(),
             impl_->tracks.size());
    return ok();
}

bool Compositor::pumps_active() const noexcept {
    return !impl_->tracks.empty() && impl_->tracks.front().pump != nullptr;
}

void Compositor::set_frame_ready_callback(std::function<void()> cb) {
    impl_->frame_ready_cb = cb;
    for (auto& t : impl_->tracks) {
        if (t.pump) t.pump->set_frame_ready_callback(cb);
    }
}

std::size_t Compositor::scrub_proxy_count() const noexcept {
    std::size_t total = 0;
    for (const auto& t : impl_->tracks) {
        if (t.pump)       total += t.pump->scrub_proxy_count();
        else if (t.track) total += t.track->scrub_proxy_count();
    }
    return total;
}

void Compositor::play() {
    AVF_INFO(TAG, "play(): scrub_fill_active=false (close fill sources)");
    // B-strict (ADR-0015): playing closes every fill source so playback uses
    // zero fill codecs. Pause re-opens them. Done before pump->play() so the
    // fill thread has a chance to flush before the preview decoders compete
    // for the codec budget.
    impl_->scrub_fill_active = false;
    for (auto& t : impl_->tracks) {
        if (t.pump) t.pump->set_scrub_fill_active(false);
    }
    for (auto& t : impl_->tracks) if (t.pump) t.pump->play();
}

void Compositor::pause() {
    AVF_INFO(TAG,
             "pause(): snap scrub_center=%.3fs (playhead) -> fill_active=true",
             impl_->playhead_tl_ns / 1e9);
    for (auto& t : impl_->tracks) if (t.pump) t.pump->pause();
    // Snap the Scrub Window center onto the live playhead BEFORE flipping
    // fill_active true. Without this, "play 0s → 60s → pause" would densify
    // around 0s (the last seek) instead of 60s (where the user stopped):
    // set_playhead is called every tick during playback, but we only commit
    // its value into scrub_center on pause so playback itself doesn't churn
    // window_seq. Order matters — center first, then activate, so the fill
    // thread's wake-up snapshot already sees the new center.
    impl_->scrub_center_tl_ns = impl_->playhead_tl_ns;
    for (auto& t : impl_->tracks) {
        if (t.pump) t.pump->set_scrub_center(ClockTime{impl_->playhead_tl_ns});
    }
    impl_->scrub_fill_active = true;
    for (auto& t : impl_->tracks) {
        if (t.pump) t.pump->set_scrub_fill_active(true);
    }
}

void Compositor::seek(ClockTime t) {
    const int64_t tn = t.is_valid() ? t.nanoseconds() : 0;
    AVF_INFO(TAG, "seek(): %.3fs (scrub_center follows)", tn / 1e9);
    if (impl_->scrub_last_seek_ns != INT64_MIN && tn != impl_->scrub_last_seek_ns) {
        impl_->scrub_prefer_after = tn < impl_->scrub_last_seek_ns;
    }
    impl_->scrub_last_seek_ns = tn;
    // Move the Scrub Window center alongside the playhead (ADR-0015): the
    // fill priority and eviction direction follow the user's gesture.
    impl_->scrub_center_tl_ns = tn;
    for (auto& pt : impl_->tracks) {
        if (!pt.pump) continue;
        pt.pump->set_playhead(t);
        pt.pump->seek(t);
        pt.pump->set_scrub_center(t);
        // Invalidate hold-last so a stale frame from before the seek can't show.
        pt.has_last = false;
    }
}

// --- Scrub Window setters (ADR-0015): cache + fan out to every pump --------

void Compositor::set_scrub_center(ClockTime timeline_time) noexcept {
    impl_->scrub_center_tl_ns = timeline_time.is_valid() ? timeline_time.nanoseconds() : 0;
    for (auto& t : impl_->tracks) {
        if (t.pump) t.pump->set_scrub_center(timeline_time);
    }
}

void Compositor::set_scrub_geometry(int64_t dense_span_ns,
                                    int64_t dense_interval_ns,
                                    int64_t coarse_interval_ns) noexcept {
    if (dense_span_ns      > 0) impl_->scrub_dense_span_ns      = dense_span_ns;
    if (dense_interval_ns  > 0) impl_->scrub_dense_interval_ns  = dense_interval_ns;
    if (coarse_interval_ns > 0) impl_->scrub_coarse_interval_ns = coarse_interval_ns;
    for (auto& t : impl_->tracks) {
        if (t.pump)
            t.pump->set_scrub_geometry(dense_span_ns, dense_interval_ns,
                                        coarse_interval_ns);
    }
}

void Compositor::set_scrub_byte_budget(std::size_t bytes) noexcept {
    impl_->scrub_byte_budget = bytes;
    for (auto& t : impl_->tracks) {
        if (t.pump) t.pump->set_scrub_byte_budget(bytes);
    }
}

void Compositor::set_scrub_fill_active(bool active) noexcept {
    impl_->scrub_fill_active = active;
    for (auto& t : impl_->tracks) {
        if (t.pump) t.pump->set_scrub_fill_active(active);
    }
}

bool Compositor::wait_pumps_ready(int timeout_ms) {
    bool all = true;
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms);
    for (auto& t : impl_->tracks) {
        if (!t.pump) continue;
        const auto now = std::chrono::steady_clock::now();
        const int remaining_ms = now >= deadline
            ? 0
            : static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - now).count());
        all = t.pump->wait_ready(remaining_ms) && all;
    }
    return all;
}

void Compositor::set_playhead(ClockTime t) {
    if (t.is_valid()) impl_->playhead_tl_ns = t.nanoseconds();
    for (auto& pt : impl_->tracks) if (pt.pump) pt.pump->set_playhead(t);
}

Result<void> Compositor::sample_composite(ClockTime t, CachedFrame& out,
                                          bool& all_eos) {
    if (!pumps_active()) {
        return fail(ErrorCode::InvalidState, "Compositor: pumps not started");
    }
    all_eos = true;
    std::vector<CachedFrame> frames(impl_->tracks.size());
    // P1 of ADR-0013: per-track, prefer the pump's decoded ring frame when it
    // is within tolerance of t (exact, full-res); else fall back to the
    // nearest Proxy Frame from the track's Scrub Cache (non-blocking,
    // read-only); else hold-last; else black. Tolerance starts at 200ms — a
    // proxy beats a far-off ring frame, but a frame within the tick's
    // composition window IS the exact frame and should not be replaced.
    constexpr int64_t kExactToleranceNs = 200'000'000LL;
    const int64_t tn = t.is_valid() ? t.nanoseconds() : 0;
    for (size_t i = 0; i < impl_->tracks.size(); ++i) {
        auto& pt = impl_->tracks[i];
        CachedFrame f;
        const bool    got = pt.pump->sample(t, f);
        const int64_t fn  = (got && f.pts.is_valid()) ? f.pts.nanoseconds()
                                                      : INT64_MIN;
        const int64_t diff = (fn == INT64_MIN) ? INT64_MAX
                                               : (tn >= fn ? tn - fn : fn - tn);
        const bool exact_close = got && diff <= kExactToleranceNs;
        if (exact_close) {
            pt.last_frame = f;
            pt.has_last   = true;
            frames[i]     = f;
        } else {
            CachedFrame proxy;
            if (pt.pump->scrub_sample(t, impl_->scrub_prefer_after, proxy)) {
                // Don't promote the proxy to has_last — has_last tracks the
                // latest EXACT frame, so a later tick can replace the on-
                // screen proxy when the (slow) decode lands (R2 convergence).
                frames[i] = proxy;
            } else if (pt.has_last) {
                frames[i] = pt.last_frame;     // hold-last on underrun
            } else if (got) {
                // No proxy AND no hold-last yet: rather than flash black,
                // accept whatever the pump returned (typically the cold-
                // start frame from the very first do_seek).
                pt.last_frame = f;
                pt.has_last   = true;
                frames[i]     = f;
            } else {
                // Cold: nothing decoded yet AND no proxy yet → black.
                frames[i].texture = 0;
                frames[i].width = frames[i].height = 0;
                frames[i].pts   = t;
                frames[i].black = true;
            }
        }
        if (!pt.pump->reached_eos()) all_eos = false;
    }

    if (impl_->tracks.size() == 1) {
        out = frames[0];
        out.pts = t;
        // Single-track sample-composite path: no FBO blend, so we mirror
        // get_frame_at and apply per-track-then-global Effect Track scopes
        // (issue 0017 / 0018) right here.
        impl_->apply_effects_single_track(out, t);
    } else if (!impl_->composite(frames, t, out)) {
        out.texture = 0;
        out.width   = 0;
        out.height  = 0;
        out.pts     = t;
        out.black   = true;
        impl_->maybe_apply_effect(out, t);   // global only; black is mostly a no-op
    } else {
        out.pts = t;  // tick time drives the timeline, not the sampled frame pts
        impl_->maybe_apply_effect(out, t);   // composite() already did per-track
    }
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
