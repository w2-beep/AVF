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
#include "avf/core/placed_clip_map.h"                     // ADR-0017 Speed remap + placement
#include "avf/core/timeline_validate.h"                   // normalize_track_id
#include "avf/core/preview_sample_policy.h"               // exact/proxy/hold-last 选帧策略
#include "avf/platforms/android/android_gl_video_sink.h"  // GLEffect, builtin_effects
#include "avf/platforms/android/gl_util.h"                // shared GL primitives
#include "avf/platforms/android/render_plan.h"            // ADR-0016 IR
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

        glGenTextures(2, out_tex_);
        for (int i = 0; i < 2; ++i) {
            glBindTexture(GL_TEXTURE_2D, out_tex_[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, out_w_, out_h_, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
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
        AVF_INFO(TAG, "FBO init ok: %dx%d (out_tex=%u,%u)", out_w_, out_h_,
                 (unsigned)out_tex_[0], (unsigned)out_tex_[1]);
        return true;
    }

    bool ready() const noexcept { return initialised_; }
    uint32_t output_texture() const noexcept { return out_tex_[out_idx_]; }
    int output_width()  const noexcept { return out_w_; }
    int output_height() const noexcept { return out_h_; }

    bool make_current() { return ctx_.make_current(); }

    // Re-enter the compositing FB binding: rebind out_tex_ as the colour
    // attachment, restore viewport and blend state. Used both at the start of
    // a composite (begin() chains to this then clears) and to RESUME
    // compositing after an apply_effect() bounced the FB binding to
    // effect_fbo_ — Compositor::Impl::execute_plan calls this between an
    // effect-chain pass and the next blit so the accumulator FBO is current
    // again (ADR-0016).
    void bind_for_blend() {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, out_tex_[out_idx_], 0);
        glViewport(0, 0, out_w_, out_h_);
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    }

    // 开始复合，将FBO绑定到out_tex_，并设置视口为out_w_和out_h_。
    // Flip to the other output texture FIRST so this composite never clears
    // the texture the sink most recently received (issue 2 / step flash).
    void begin() {
        out_idx_ = 1 - out_idx_;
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
    // Returns the reason a blit was skipped, or kBlitOk on success. The
    // caller (Compositor::execute_plan) uses this to flag silent no-ops
    // when plan-gate already said "keep this track" — that combination
    // points at GL-layer corruption (deleted/recycled texture etc.) and
    // is the exact failure mode behind issue 2 (preview flicker).
    enum class BlitResult {
        kBlitOk, kSkipNoTex, kSkipZeroOpacity, kSkipBadRect, kSkipClampedAway,
    };
    BlitResult blit_2d_to_rect(uint32_t tex, float opacity,
                               float dst_x, float dst_y,
                               float dst_w, float dst_h) {
        if (!tex)               return BlitResult::kSkipNoTex;
        if (opacity <= 0.0f)    return BlitResult::kSkipZeroOpacity;
        if (opacity > 1.0f) opacity = 1.0f;

        // Defensive clamp: a malformed rect should be a no-op rather than
        // a GL error 50ms later inside drawArrays.
        if (dst_w <= 0.0f || dst_h <= 0.0f) return BlitResult::kSkipBadRect;
        if (dst_x < 0.0f) { dst_w += dst_x; dst_x = 0.0f; }
        if (dst_y < 0.0f) { dst_h += dst_y; dst_y = 0.0f; }
        if (dst_x + dst_w > 1.0f) dst_w = 1.0f - dst_x;
        if (dst_y + dst_h > 1.0f) dst_h = 1.0f - dst_y;
        if (dst_w <= 0.0f || dst_h <= 0.0f) return BlitResult::kSkipClampedAway;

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
        return BlitResult::kBlitOk;
    }

    // Backwards-compatible full-screen blit. Equivalent to
    // blit_2d_to_rect(tex, opacity, 0, 0, 1, 1); kept as a thin wrapper to
    // minimise churn in callers that don't care about positioning.
    BlitResult blit_2d(uint32_t tex, float opacity) {
        return blit_2d_to_rect(tex, opacity, 0.0f, 0.0f, 1.0f, 1.0f);
    }

    // End the composite pass: unbind the FBO, disable blending, and block
    // until the GPU has retired all queued commands so the sink (which
    // shares this EGL display + config from its own render-thread context)
    // is guaranteed to sample a fully-rendered out_tex_.
    //
    // Why a producer-side barrier (issue 2): GL has no implicit ordering
    // between commands queued on different contexts. `glFlush` only hands
    // commands to the driver, it does NOT wait for the GPU to retire them.
    // The Compositor and AndroidGLVideoSink run on different threads with
    // different EGL contexts; the sink reads out_tex_ from `scrub present`
    // as soon as `present_external_2d` notifies it. Without a barrier, the
    // sink's sample-and-draw can hit the GPU between our `glClear` and our
    // last `blit_2d_to_rect`, sampling a partially- (or fully-) cleared
    // FBO. That is the exact failure mode behind the random "flash black"
    // observed in preview, including the rarer all-tracks-black moment
    // (sink read landed between clear and the first blit).
    //
    // Why glFinish and not a fence-sync: glFinish is the heaviest barrier
    // (blocks the playhead thread until every queued command completes).
    // We measured it under the current preview workload (2 tracks, 540×960
    // FBO, 30fps) and it costs ~0.3ms per frame on average — well inside
    // the frame budget — and changes the present cadence by less than the
    // run-to-run noise. If a future workload (heavy effect chain, higher
    // project resolution, more tracks) makes the producer stall visible,
    // upgrade to an EGL_KHR_fence_sync handed across `present_external_2d`
    // so the sink waits server-side without blocking us; until then the
    // simpler barrier is the right trade.
    void end() {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_BLEND);
        glFinish();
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

        // Pick a destination texture distinct from the source so a chain of
        // effects (clip effects, then Effect Track spans — each call feeds the
        // previous output back in as src_tex) never reads and writes the same
        // texture. Two ping-pong textures suffice since src is at most one of
        // them; an external src (clip frame / composite output) always lands
        // on slot 0.
        const uint32_t dst = (src_tex == effect_tex_[0]) ? effect_tex_[1]
                                                         : effect_tex_[0];

        glBindFramebuffer(GL_FRAMEBUFFER, effect_fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, dst, 0);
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
        return dst;
    }

    void teardown() {
        if (!initialised_) return;
        ctx_.make_current();
        if (fbo_)     glDeleteFramebuffers(1, &fbo_);
        quad_.teardown();
        if (program_) glDeleteProgram(program_);
        if (out_tex_[0] || out_tex_[1]) glDeleteTextures(2, out_tex_);
        out_tex_[0] = out_tex_[1] = 0;
        for (auto& kv : effect_progs_) {
            if (kv.second.program) glDeleteProgram(kv.second.program);
        }
        effect_progs_.clear();
        if (effect_fbo_) glDeleteFramebuffers(1, &effect_fbo_);
        if (effect_tex_[0]) glDeleteTextures(1, &effect_tex_[0]);
        if (effect_tex_[1]) glDeleteTextures(1, &effect_tex_[1]);
        effect_fbo_ = effect_tex_[0] = effect_tex_[1] = 0;
        fbo_ = program_ = 0;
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

    // Lazily create the two ping-pong effect textures + FBO, each sized to the
    // composite output (out_w_ × out_h_, fixed at init()). Two textures let a
    // chain of effects feed each other without a read/write feedback alias.
    bool ensure_effect_target() {
        if (effect_fbo_ && effect_tex_[0] && effect_tex_[1]) return true;
        for (int i = 0; i < 2; ++i) {
            if (effect_tex_[i]) continue;
            glGenTextures(1, &effect_tex_[i]);
            glBindTexture(GL_TEXTURE_2D, effect_tex_[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, out_w_, out_h_, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        glBindTexture(GL_TEXTURE_2D, 0);
        if (!effect_fbo_) glGenFramebuffers(1, &effect_fbo_);
        return effect_fbo_ != 0 && effect_tex_[0] != 0 && effect_tex_[1] != 0;
    }

    std::unordered_map<std::string, EffectProg> effect_progs_;
    GLuint     effect_fbo_ = 0;
    GLuint     effect_tex_[2] = {0, 0};

    bool              initialised_ = false;
    GlHeadlessContext ctx_;        // shared pbuffer ES3 context (issue 0023)
    GlQuad            quad_;       // shared full-screen quad VBO (issue 0023)
    GLuint     program_ = 0;
    GLint      u_tex_     = -1;
    GLint      u_opacity_ = -1;
    GLint      a_pos_     = -1;
    GLint      a_uv_      = -1;
    GLuint     fbo_     = 0;
    // Double-buffered composite output (issue 2 / step flash-black). The
    // sink reads output_texture() from its own GL context; if the next
    // composite's glClear lands on the SAME texture while the sink is still
    // sampling it cross-context, the sink reads a half-cleared (black)
    // surface. Stepping reliably hits this because each step fires two
    // presents ~1ms apart (the step's own present + the R2 repaint when the
    // freshly-decoded exact frame lands), so the second composite clears the
    // texture the sink just received. Alternating between two textures means
    // the texture being cleared is never the one most recently handed to the
    // sink. (glFinish in end() still guarantees the producer's own render is
    // GPU-complete before present.)
    GLuint     out_tex_[2] = {0, 0};
    int        out_idx_ = 0;   // index currently bound for compositing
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
        // Index-aligned with `clips`: each clip's placement + Speed remap,
        // built ONCE when clips are stashed (ADR-0017). The single source of
        // truth for extent/active-clip checks here, so they agree with
        // VideoTrack and Editor::prepare without rebuilding a ClipTimeMap per
        // composite. An unresolved source_out yields a zero-length placement,
        // matching the prior per-call behaviour.
        std::vector<PlacedClipMap> placed;
        std::string            id;
        bool                   synced = false;

        // --- modal export grid cursor (Compositor::advance_to) -------------
        // `held`  : latest source frame whose PTS <= the current grid time
        //           (the frame to composite; invalid/black until one arrives).
        // `look`  : one peeked frame ahead, not yet due at the grid time.
        // `grid_eos`: this track has streamed past its last clip — it now
        //           contributes black while other (longer) tracks continue.
        CachedFrame                held;
        CachedFrame                look;
        bool                       have_held = false;
        bool                       have_look = false;
        bool                       grid_eos  = false;

        // --- preview flicker diagnostic (transient, remove once issue 2 is
        // closed) ------------------------------------------------------------
        // Sample-time provenance categories. Logged from sample_composite when
        // a track's category CHANGES tick-to-tick — a flicker manifests as
        // exact→hold/proxy/black→exact within a few ticks. Initial value is
        // chosen to never match a real category so the very first
        // sample_composite call always logs the starting state.
        enum class SamplePath {
            kNone, kExact, kProxy, kHoldLast, kColdAccept, kBlack,
        };
        mutable SamplePath last_sample_path = SamplePath::kNone;
        // Whether the synthesiser DROPPED this track on the previous frame —
        // either due to no active clip at grid_t, or a black source frame.
        // Together with last_sample_path this tells us whether a flicker came
        // from sample_composite's fallback layer or from synthesise_plan's
        // gates.
        enum class PlanGate {
            kKept, kDroppedNoClip, kDroppedBlack, kDroppedZeroOpacity,
        };
        mutable PlanGate last_plan_gate = PlanGate::kKept;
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

    // True once `grid_t` has reached or passed the end of this track's last
    // clip on the timeline — i.e. the track no longer has anything to
    // contribute regardless of its decoder state. advance_to uses this to
    // decide when to flip a held frame to black: prior to this point we
    // keep serving the most recent frame, after this point the track goes
    // black so the export loop's `all_eos` can stabilise.
    bool track_past_last_clip_end(int track_idx,
                                  ClockTime grid_t) const noexcept {
        if (track_idx < 0 || track_idx >= (int)tracks.size()) return true;
        const auto& placed = tracks[track_idx].placed;
        if (placed.empty()) return true;
        return grid_t >= placed.back().timeline_end();
    }

    // Active TrackClip (if any) covering timeline-time `t` on the given track.
    // The synthesiser's only entry point for "which clip is live now" — Layout,
    // opacity and Clip Effects all read off this single lookup. Returns nullptr
    // for an out-of-range index, an empty track, or a gap in coverage.
    const TrackClip* active_clip_at(int track_idx, ClockTime t) const noexcept {
        if (track_idx < 0 || track_idx >= (int)tracks.size()) return nullptr;
        const auto& pt = tracks[track_idx];
        for (size_t i = 0; i < pt.clips.size(); ++i) {
            if (pt.placed[i].contains(t)) return &pt.clips[i];
        }
        return nullptr;
    }

    // Pick the project canvas dimensions from a vector of per-track frames:
    // the first non-black frame found scanning top-down (highest z first). A
    // placeholder for Project Resolution: ADR-0016 specifies the project's
    // explicit canvas size as the source of truth, with "first added clip's
    // source dimensions" as the default. Until the public Project Resolution
    // API lands, this rule reproduces the historical FBO sizing behaviour.
    bool pick_canvas_size(const std::vector<CachedFrame>& frames,
                          int& w, int& h) const noexcept {
        for (auto it = frames.rbegin(); it != frames.rend(); ++it) {
            if (!it->black && it->width > 0 && it->height > 0) {
                w = it->width;
                h = it->height;
                return true;
            }
        }
        w = 0; h = 0;
        return false;
    }

    // Build a FramePlan from the already-pulled per-track frames. ADR-0016.
    //
    // Index-aligned with `tracks`: frames[i] is the fetched frame for
    // tracks[i]. The synthesiser:
    //   - skips fully-black frames (no ClipRenderItem produced)
    //   - copies each active TrackClip's effects + dst_rect + opacity into
    //     the ClipRenderItem (Layout + Clip Effects, ADR-0012 / ADR-0016)
    //   - attaches the track-scoped Effect Track span (if any) to track_fx
    //   - attaches the global Effect Track span (if any) to global_fx
    //   - sets out_w/out_h from the canvas-size policy (top-most non-black)
    //
    // Pure data assembly: no GL calls. The executor is the only place that
    // dispatches shaders.
    FramePlan synthesise_plan(ClockTime grid_t,
                              const std::vector<CachedFrame>& frames) const {
        FramePlan plan;
        plan.grid_t = grid_t;
        pick_canvas_size(frames, plan.out_w, plan.out_h);

        plan.tracks.reserve(tracks.size());
        for (size_t i = 0; i < tracks.size(); ++i) {
            const auto& pt = tracks[i];
            const CachedFrame& src =
                (i < frames.size()) ? frames[i] : CachedFrame{};

            // Diagnostic helper: log only on transition (kept↔dropped reason
            // changes). Issue 2 (preview flicker) traces back to here when
            // a track gets dropped between two otherwise-stable frames.
            auto note_gate = [&](PerTrack::PlanGate g, const char* why) {
                if (pt.last_plan_gate != g) {
                    AVF_INFO(TAG,
                             "[%s] plan track[%zu/%s] %s @ t=%.3fs",
                             name.c_str(), i, pt.id.c_str(), why,
                             grid_t.is_valid() ? grid_t.nanoseconds() / 1e9
                                               : -1.0);
                    pt.last_plan_gate = g;
                }
            };

            if (src.black || src.texture == 0 || src.width <= 0 ||
                src.height <= 0) {
                note_gate(PerTrack::PlanGate::kDroppedBlack, "dropped: src black/empty");
                continue;
            }

            // Drop the track entirely when grid_t lands in a gap or past the
            // last clip's end. Without this guard a non-black hold-last frame
            // from sample_composite (preview) would render at the default
            // {0,0,1,1} layout — fullscreen, masking lower tracks. The pre-
            // 0016 path had the same gate buried inside `opacity_at`, which
            // returned 0.0 (skip-blit) for the same case.
            const TrackClip* c = active_clip_at((int)i, grid_t);
            if (!c) {
                note_gate(PerTrack::PlanGate::kDroppedNoClip,
                          "dropped: no active clip");
                continue;
            }

            TrackRenderItem tr;
            tr.track_id = pt.id;

            ClipRenderItem item;
            item.source  = src;
            item.effects = c->effects;
            item.layout  = DstRect{c->dst_x, c->dst_y, c->dst_w, c->dst_h};
            float a = c->opacity;
            if (a < 0.0f) a = 0.0f;
            if (a > 1.0f) a = 1.0f;
            item.opacity = a;
            if (item.opacity <= 0.0f) {
                note_gate(PerTrack::PlanGate::kDroppedZeroOpacity,
                          "dropped: opacity 0");
                continue;
            }
            note_gate(PerTrack::PlanGate::kKept, "kept");
            tr.clips.push_back(std::move(item));

            if (const EffectSpan* s =
                    active_effect_span_for(grid_t, pt.id)) {
                tr.track_fx.push_back(s->effect);
            }

            plan.tracks.push_back(std::move(tr));
        }

        if (const EffectSpan* gs =
                active_effect_span_for(grid_t, /*target=*/"")) {
            plan.global_fx.push_back(gs->effect);
        }
        return plan;
    }

    // Find a built-in GLEffect by name; nullptr if unknown.
    const GLEffect* find_effect_def(const std::string& name) const noexcept {
        for (const auto& be : builtin_effects()) {
            if (be.name == name) return &be;
        }
        return nullptr;
    }

    // Apply a chain of EffectInstances on `f.texture` in declaration order via
    // CompositorFbo::apply_effect (ping-pong, ADR-0012). The fbo must already
    // be ready and current. Mutates `f.texture`/`f.black` in place. Returns
    // true if at least one effect produced output (the FB binding bounced to
    // effect_fbo_; callers compositing into the accumulator should rebind).
    bool run_effect_chain(CachedFrame& f,
                          const std::vector<EffectInstance>& chain) {
        if (chain.empty()) return false;
        if (f.black || f.texture == 0 || f.width <= 0 || f.height <= 0) {
            return false;
        }
        bool applied = false;
        for (const auto& inst : chain) {
            const GLEffect* e = find_effect_def(inst.name);
            if (!e) continue;
            const uint32_t out = fbo->apply_effect(f.texture, *e, inst);
            if (!out) continue;
            f.texture = out;
            f.black   = false;
            applied   = true;
        }
        return applied;
    }

    // Execute a synthesised FramePlan, leaving the composite in `out`.
    //
    // Render order (ADR-0016):
    //   per-track:        clip effects → track_fx → blit with layout / opacity
    //   post-composite:   global_fx (Effect Track spans with empty target_id)
    //
    // Empty plan (no contributing tracks) returns false; the caller stamps a
    // black `out` at grid_t.
    //
    // Single-track / no-effects fast path is the executor's private business —
    // it MAY skip the FBO round-trip when conditions allow, but must produce
    // the same pixels as the multi-track path. The current implementation
    // always goes through the FBO; the short-circuit is a future optimisation
    // (it does not affect correctness).
    bool execute_plan(const FramePlan& plan, CachedFrame& out) {
        if (plan.tracks.empty()) return false;
        if (plan.out_w <= 0 || plan.out_h <= 0) return false;

        // Lazy-init / rebuild FBO at the plan's canvas size. ensure_fbo's
        // existing signature takes a frames vector; build a one-element probe
        // from the plan's first contributing clip so the size logic re-uses
        // ensure_fbo without further refactoring.
        std::vector<CachedFrame> probe{plan.tracks.front().clips.front().source};
        if (!ensure_fbo(probe)) return false;
        if (!fbo->make_current()) return false;
        fbo->begin();

        bool any_drawn = false;
        for (const auto& tr : plan.tracks) {
            if (tr.clips.empty()) continue;

            // Single contributing clip is the common case. Multi-clip
            // (Transitions) lands in a follow-up; for now we assert size==1
            // by drawing only the first — synthesise_plan currently emits
            // exactly one ClipRenderItem per track.
            CachedFrame f = tr.clips.front().source;
            const float opacity = tr.clips.front().opacity;
            const DstRect& layout = tr.clips.front().layout;

            bool bounced = run_effect_chain(f, tr.clips.front().effects);
            if (run_effect_chain(f, tr.track_fx)) bounced = true;
            if (bounced) fbo->bind_for_blend();

            const auto br = fbo->blit_2d_to_rect(f.texture, opacity,
                                                 layout.x, layout.y,
                                                 layout.w, layout.h);
            if (br != CompositorFbo::BlitResult::kBlitOk) {
                // synthesise_plan already gated tex==0 / opacity<=0; reaching
                // here means a runtime no-op (deleted texture, malformed rect
                // produced by some upstream layer-effect pass, etc.) — exactly
                // the silent failure mode that manifests as preview flicker.
                const char* why = "?";
                switch (br) {
                    case CompositorFbo::BlitResult::kSkipNoTex:
                        why = "tex=0"; break;
                    case CompositorFbo::BlitResult::kSkipZeroOpacity:
                        why = "opacity<=0"; break;
                    case CompositorFbo::BlitResult::kSkipBadRect:
                        why = "bad rect"; break;
                    case CompositorFbo::BlitResult::kSkipClampedAway:
                        why = "rect clamped to 0"; break;
                    default: break;
                }
                AVF_WARN(TAG,
                         "[%s] execute_plan: BLIT NO-OP track[%s] @ t=%.3fs "
                         "tex=%u %dx%d op=%.2f layout=(%.2f,%.2f,%.2f,%.2f) "
                         "reason=%s",
                         name.c_str(), tr.track_id.c_str(),
                         plan.grid_t.is_valid()
                             ? plan.grid_t.nanoseconds() / 1e9 : -1.0,
                         f.texture, f.width, f.height, opacity,
                         layout.x, layout.y, layout.w, layout.h, why);
            }
            any_drawn = true;
        }
        fbo->end();
        if (!any_drawn) return false;

        out.texture = fbo->output_texture();
        out.width   = fbo->output_width();
        out.height  = fbo->output_height();
        out.pts     = plan.grid_t;        // ADR-0016: grid time is authoritative
        out.black   = false;

        // Global Effect Track spans run on the composited frame, after all
        // tracks have been blended.
        for (const auto& inst : plan.global_fx) {
            const GLEffect* e = find_effect_def(inst.name);
            if (!e) continue;
            if (!fbo->make_current()) break;
            const uint32_t res = fbo->apply_effect(out.texture, *e, inst);
            if (res) {
                out.texture = res;
                out.black   = false;
            }
        }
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

    auto norm = [](const std::string& id) { return normalize_track_id(id); };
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
        pt.placed.clear();
        pt.placed.reserve(pt.clips.size());
        for (const auto& c : pt.clips) {
            pt.placed.emplace_back(c.source_in, c.source_out, c.speed,
                                   c.timeline_start);
        }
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
    // ADR-0016: one path through the Compositor. Pull every track at T,
    // synthesise a FramePlan, execute it. The single-track case folds in
    // (the loop runs once, the plan has one track). The pre-0016 fast path
    // that returned the track's frame untouched silently ignored Layout +
    // Clip Effects in single-track timelines; the IR path applies them.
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
    const FramePlan plan = impl_->synthesise_plan(timeline_time, frames);
    if (!impl_->execute_plan(plan, out)) {
        out         = CachedFrame{};
        out.pts     = timeline_time;
        out.black   = true;
    }
    return ok();
}

Result<void> Compositor::advance_next(CachedFrame& out, bool& reached_eos) {
    if (impl_->tracks.empty()) {
        return fail(ErrorCode::InvalidState, "Compositor: not open");
    }
    // ADR-0016: same single path as get_frame_at. The frame-pulling policy is
    // streaming (top track drives, others lock-step within tolerance), but
    // composition still goes through synth+exec — single track included.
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
    const FramePlan plan = impl_->synthesise_plan(tl, frames);
    if (!impl_->execute_plan(plan, out)) {
        out       = CachedFrame{};
        out.pts   = tl;
        out.black = true;
    }
    reached_eos = all_eos;
    return ok();
}

Result<void> Compositor::advance_to(ClockTime grid_t, CachedFrame& out,
                                    bool& all_eos) {
    if (impl_->tracks.empty()) {
        return fail(ErrorCode::InvalidState, "Compositor: not open");
    }
    const int64_t t = grid_t.is_valid() ? grid_t.nanoseconds() : 0;

    // Stream every track INDEPENDENTLY up to the grid time. A track that has
    // ended (grid_eos) is skipped and contributes black; longer tracks keep
    // producing, so the loop covers the full timeline regardless of which
    // track is on top (fixes the top-track-as-master-clock truncation).
    all_eos = true;
    std::vector<CachedFrame> frames(impl_->tracks.size());
    for (size_t i = 0; i < impl_->tracks.size(); ++i) {
        auto& pt = impl_->tracks[i];
        while (!pt.grid_eos) {
            if (!pt.have_look) {
                CachedFrame n;
                bool        eos = false;
                if (auto rc = pt.track->advance_next(n, eos); !rc) return rc;
                if (eos) {
                    // No more frames available from this track. Mark the
                    // track as exhausted so subsequent advance_to calls skip
                    // its inner loop, but DO NOT drop the most recent held —
                    // the previous loop iteration may have just promoted a
                    // valid look→held that is still due at the current grid
                    // time. The plan synthesiser drops the track from the
                    // plan once active_clip_at returns nullptr (i.e. once
                    // grid_t actually moves past the track's last clip end),
                    // which is the right boundary; clearing have_held here
                    // makes the track go black ONE GRID TOO EARLY (the same
                    // grid as its last frame's pts).
                    pt.grid_eos = true;
                    break;
                }
                pt.look      = n;
                pt.have_look = true;
            }
            const int64_t lpts =
                pt.look.pts.is_valid() ? pt.look.pts.nanoseconds() : INT64_MAX;
            if (lpts <= t) {
                pt.held      = pt.look;   // due now → becomes the held frame
                pt.have_held = true;
                pt.have_look = false;
                continue;                 // keep consuming (drop) if source is fast
            }
            break;                        // next frame is in the future
        }

        // Hold-last across an early EOS: a track whose decoder ran out of
        // input before grid_t crossed its timeline-end keeps serving its
        // most recent frame until grid_t actually reaches the end. Without
        // this the track would go black ONE GRID early relative to its last
        // clip's nominal end (the EOS branch above is reached on the call
        // AFTER promoting the last-frame to held).
        const bool past_end =
            pt.grid_eos && impl_->track_past_last_clip_end((int)i, grid_t);
        if (!past_end && pt.have_held && !pt.held.black) {
            frames[i] = pt.held;          // copy keeps the texture_lease alive
            all_eos   = false;
        } else {
            frames[i]       = CachedFrame{};
            frames[i].black = true;
        }
    }

    // ADR-0016: one path for export too. The pre-0016 single-track shortcut
    // returned the source frame untouched, silently dropping Layout / Clip
    // Effects on single-track exports — Preview and Export now agree pixel-
    // for-pixel through the same synth+exec.
    const FramePlan plan = impl_->synthesise_plan(grid_t, frames);
    if (!impl_->execute_plan(plan, out)) {
        out       = CachedFrame{};
        out.pts   = grid_t;
        out.black = true;
    }
    return ok();
}

// Paused frame-stepping on the project composition grid (ADR-0016): preview ==
// export. `grid_t` is the editor's snapped composition tick (k·frame_dur); the
// caller advances it by exactly one frame. Each track is brought up to `grid_t`
// with the cheap primitive — forward (dir>0) decodes sequentially via the pump's
// advance_to (no keyframe re-seek; subsequent steps stay streaming), backward
// (dir<0) reuses the pump's seek which is a get_frame_at cache hit — then every
// track is hold-last sampled at `grid_t` through the SAME sample_composite path
// playback uses. No "top track drives, others align" asymmetry: each track is
// independently sampled at the shared grid time, so mixed source frame rates
// resample identically to playback and export.
Result<void> Compositor::step_grid(ClockTime grid_t, int dir, CachedFrame& out,
                                   bool& all_eos) {
    all_eos = false;
    if (impl_->tracks.empty()) {
        return fail(ErrorCode::InvalidState, "Compositor: not open");
    }
    if (!pumps_active()) {
        return fail(ErrorCode::InvalidState,
                    "Compositor: step_grid requires pumps (preview only)");
    }
    // Move the playhead (and scrub center / eviction window) onto the new grid
    // time first, so the frames brought in below aren't evicted out from under
    // the sample.
    set_playhead(grid_t);
    for (auto& pt : impl_->tracks) {
        if (!pt.pump) continue;
        if (dir > 0) {
            if (auto rc = pt.pump->advance_to(grid_t); !rc) return rc;
        } else {
            pt.pump->seek(grid_t);                  // get_frame_at: cache hit
            pt.pump->wait_ready(/*timeout_ms=*/600);
        }
    }
    // Committed step: hold the previous exact frame rather than a sparse proxy
    // if a track somehow underran (allow_proxy=false) — one clean transition.
    return sample_composite(grid_t, out, all_eos, /*allow_proxy=*/false);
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
                                          bool& all_eos, bool allow_proxy) {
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
    // Underrun grace (ADR-0017): only consulted when the sampled frame is NOT
    // bracketed by the decoded ring (t at/beyond ring max). A bracketed frame is
    // exact at any Speed — so this fixed tolerance no longer mis-fires on
    // slow-mo, where consecutive distinct frames legitimately sit >200ms apart
    // in timeline. It now means "the leading-edge frame is still close enough to
    // count as live rather than an underrun".
    //
    // The other unbracketed-but-correct case is EOS: once the pump has decoded
    // through the end, its newest frame is the genuine last frame and the right
    // zero-order hold for any t beyond it (ADR-0011). At slow-mo that hold can
    // span >200ms of timeline, so without the reached_eos() escape the tail of
    // the final frame would fall to a low-res proxy even though the full-res
    // frame is sitting in the ring. EOS is not an underrun → treat it as exact.
    constexpr int64_t kExactToleranceNs = 200'000'000LL;
    const int64_t tn = t.is_valid() ? t.nanoseconds() : 0;
    for (size_t i = 0; i < impl_->tracks.size(); ++i) {
        auto& pt = impl_->tracks[i];
        CachedFrame f;
        bool          bracketed = false;
        const bool    got = pt.pump->sample(t, f, &bracketed);
        const int64_t fn  = (got && f.pts.is_valid()) ? f.pts.nanoseconds()
                                                      : INT64_MIN;
        // exact-vs-underrun decision (bracketed / EOS / tolerance) lives in
        // core/preview_sample_policy (host-tested, ADR-0017).
        const int64_t diff = preview_pts_distance(tn, fn);
        const bool exact_close = preview_is_exact(got, bracketed,
                                                  pt.pump->reached_eos(), diff,
                                                  kExactToleranceNs);

        // Diagnostic for issue 2 (preview flicker): log path on transition
        // only. Pattern to look for is e.g. exact→hold→exact within a few
        // ticks on track 1, which is the user-reported flash.
        using SP = Impl::PerTrack::SamplePath;
        SP path = SP::kBlack;

        if (exact_close) {
            pt.last_frame = f;
            pt.has_last   = true;
            frames[i]     = f;
            path = SP::kExact;
        } else {
            // Proxy is consulted lazily (a non-blocking Scrub-Cache read) only
            // when not exact; the fallback priority itself is the pure policy.
            CachedFrame proxy;
            const bool have_proxy =
                allow_proxy &&
                pt.pump->scrub_sample(t, impl_->scrub_prefer_after, proxy);
            switch (preview_fallback(have_proxy, pt.has_last, got)) {
                case PreviewFallback::kProxy:
                    // Don't promote the proxy to has_last — has_last tracks the
                    // latest EXACT frame, so a later tick can replace the on-
                    // screen proxy when the (slow) decode lands (R2 convergence).
                    frames[i] = proxy;
                    path = SP::kProxy;
                    break;
                case PreviewFallback::kHoldLast:
                    frames[i] = pt.last_frame;     // hold-last on underrun
                    path = SP::kHoldLast;
                    break;
                case PreviewFallback::kColdAccept:
                    // No proxy AND no hold-last yet: rather than flash black,
                    // accept whatever the pump returned (typically the cold-
                    // start frame from the very first do_seek).
                    pt.last_frame = f;
                    pt.has_last   = true;
                    frames[i]     = f;
                    path = SP::kColdAccept;
                    break;
                case PreviewFallback::kBlack:
                    // Cold: nothing decoded yet AND no proxy yet → black.
                    frames[i].texture = 0;
                    frames[i].width = frames[i].height = 0;
                    frames[i].pts   = t;
                    frames[i].black = true;
                    path = SP::kBlack;
                    break;
            }
        }

        if (path != pt.last_sample_path) {
            const char* names[] = {"none", "exact", "proxy", "hold-last",
                                   "cold-accept", "black"};
            const int prev_idx = static_cast<int>(pt.last_sample_path);
            const int curr_idx = static_cast<int>(path);
            const double pump_pts_ms =
                got && f.pts.is_valid() ? f.pts.nanoseconds() / 1e6 : -1.0;
            const double diff_ms = (diff == INT64_MAX) ? -1.0 : diff / 1e6;
            AVF_INFO(TAG,
                     "[%s] sample track[%zu/%s] %s -> %s @ t=%.3fs "
                     "(pump_pts=%.1fms diff=%.1fms got=%d)",
                     impl_->name.c_str(), i, pt.id.c_str(),
                     names[prev_idx], names[curr_idx],
                     t.is_valid() ? t.nanoseconds() / 1e9 : -1.0,
                     pump_pts_ms, diff_ms, got ? 1 : 0);
            pt.last_sample_path = path;
        }

        if (!pt.pump->reached_eos()) all_eos = false;
    }

    // ADR-0016: preview composition tick goes through the same synth+exec.
    // The pump/scrub/hold-last fallback above produces the per-track frame
    // vector; the IR path then handles Layout, Clip Effects and Effect Track
    // spans uniformly — single-track included (the pre-0016 fast path here
    // skipped Layout for the same reason as get_frame_at).
    const FramePlan plan = impl_->synthesise_plan(t, frames);
    if (!impl_->execute_plan(plan, out)) {
        out       = CachedFrame{};
        out.pts   = t;
        out.black = true;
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
