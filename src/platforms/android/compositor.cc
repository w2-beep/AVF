#include "avf/platforms/android/compositor.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "avf/core/logger.h"
#include "avf/core/clip_transform.h"                       // ADR-0034 per-clip model matrix
#include "avf/core/layout_rect.h"                         // ADR-0024 dst_rect -> viewport + aspect-fit
#include "avf/core/placed_clip_map.h"                     // ADR-0017 Speed remap + placement
#include "avf/core/reconcile_plan.h"                       // ADR-0002 in-place reconcile diff
#include "avf/core/timeline_validate.h"                   // normalize_track_id
#include "avf/core/preview_sample_policy.h"               // exact/proxy/hold-last 选帧策略
#include "avf/core/project_resolution.h"                  // ADR-0016 Project Resolution
#include "avf/core/render_plan_synth.h"                   // ADR-0016 plan synthesis policy
#include "avf/platforms/android/android_gl_video_sink.h"  // GLEffect, builtin_effects
#include "avf/platforms/android/filmstrip_renderer.h"      // ADR-0044 Filmstrip Surface
#include "avf/platforms/android/gl_util.h"                // shared GL primitives
#include "avf/platforms/android/render_plan.h"            // ADR-0016 IR
#include "avf/platforms/android/text_pass.h"               // ADR-0036 Text Pass
#include "avf/platforms/android/image_pass.h"              // Image Clip Image Pass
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
// Plain full-screen vertex shader: maps the unit quad straight to NDC. Shared by
// every pass that has no per-clip placement — Effect Definitions and Transition
// Definitions (full-screen passes over an already-composited texture). It has NO
// u_model on purpose: those programs must not carry a transform uniform they
// never drive, or it defaults to the zero matrix and the pass renders black
// (ADR-0034). The per-clip composite path uses kCompModelVertexShader instead.
constexpr const char* kCompVertexShader = R"(#version 300 es
in vec2 a_pos;
in vec2 a_uv;
out vec2 v_uv;
void main() {
    gl_Position = vec4(a_pos, 0.0, 1.0);
    v_uv = a_uv;
}
)";

// u_model (ADR-0034): per-clip Layout transform model matrix. Identity = the
// pre-0034 full-screen quad (placement was via glViewport). For a per-clip blit
// it maps the unit quad to the clip's aspect-fitted, scaled, rotated, translated
// position; rotation needs a matrix (a viewport can only be axis-aligned). Used
// ONLY by the composite program_ (the one path that places clips); keeping
// u_model off the shared shader above means effect/transition programs cannot
// regress into the zero-matrix black-screen trap.
constexpr const char* kCompModelVertexShader = R"(#version 300 es
in vec2 a_pos;
in vec2 a_uv;
out vec2 v_uv;
uniform mat4 u_model;
void main() {
    gl_Position = u_model * vec4(a_pos, 0.0, 1.0);
    v_uv = a_uv;
}
)";

// Composite blit. Output is PREMULTIPLIED (the FBO over-blend is
// GL_ONE/GL_ONE_MINUS_SRC_ALPHA). Opaque media frames carry alpha == 1, so
// `c.a * u_opacity` reduces to the historic `u_opacity` for them — unchanged.
// A Text Pass picture (ADR-0036) carries per-pixel coverage in alpha and is
// already premultiplied (rgb = fill*coverage), so honouring `c.a` here is what
// lets text composite OVER lower tracks with transparent gaps between glyphs.
constexpr const char* kCompFragShader = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
uniform float     u_opacity;
void main() {
    vec4 c = texture(u_tex, v_uv);
    frag = vec4(c.rgb * u_opacity, c.a * u_opacity);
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

        glGenTextures(kNumOutTex, out_tex_);
        for (int i = 0; i < kNumOutTex; ++i) {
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

        program_ = gl_build_program(kCompModelVertexShader, kCompFragShader);
        if (!program_) return false;
        u_tex_     = glGetUniformLocation(program_, "u_tex");
        u_opacity_ = glGetUniformLocation(program_, "u_opacity");
        u_model_   = glGetUniformLocation(program_, "u_model");
        a_pos_     = glGetAttribLocation(program_, "a_pos");
        a_uv_      = glGetAttribLocation(program_, "a_uv");

        if (!quad_.init()) return false;

        ctx_.release();

        initialised_ = true;
        AVF_INFO(TAG, "FBO init ok: %dx%d (out_tex=%u..%u)", out_w_, out_h_,
                 (unsigned)out_tex_[0], (unsigned)out_tex_[kNumOutTex - 1]);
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
    // Advance to the next ring texture FIRST so this composite never clears a
    // texture the sink may still be presenting. A fixed ring alone is NOT
    // enough: the sink and the compositor run on unsynchronised threads, so a
    // lagging sink (stalled behind a cache-miss decode during an aggressive
    // scrub) can be mid-blitting an output texture while the compositor laps
    // the ring and glClears that very texture to black — the sink then samples
    // a half-cleared surface and flashes one black frame (proven: same output
    // texture reads px_blk=0 yet the window comes out black, then draws fine
    // 3ms later). `held_tex` is the texture the sink reports it is actively
    // presenting right now (0 when idle); we skip it (and the just-published
    // slot) so the in-flight texture is never reused mid-draw. With kNumOutTex
    // slots and at most two to avoid, a free slot always exists.
    void begin(uint32_t held_tex) {
        const int prev = out_idx_;
        for (int step = 0; step < kNumOutTex; ++step) {
            out_idx_ = (out_idx_ + 1) % kNumOutTex;
            if (out_idx_ == prev) continue;                 // never the just-published slot
            if (held_tex && out_tex_[out_idx_] == held_tex) continue;  // never the in-flight slot
            break;
        }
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
    // The single composite drawing primitive (ADR-0034). `model` places the unit
    // quad: aspect-fit + scale + rotate + translate baked into the matrix, drawn
    // into the FULL canvas viewport so a rotated/scaled picture spills across the
    // canvas and is clipped only at its edge. `model` = clip_model_matrix(layout,
    // src, canvas, transform); pass the identity matrix for a plain full-screen
    // blit (see blit_2d). Pre-gated by synthesis for tex / opacity. Since this is
    // the only path through program_, every draw sets u_model explicitly — there
    // is no shared mutable model state to reset between passes.
    BlitResult blit_2d_transformed(uint32_t tex, float opacity, const Mat4& model) {
        if (!tex)            return BlitResult::kSkipNoTex;
        if (opacity <= 0.0f) return BlitResult::kSkipZeroOpacity;
        if (opacity > 1.0f) opacity = 1.0f;

        glViewport(0, 0, out_w_, out_h_);
        glUseProgram(program_);
        if (u_model_ >= 0) {
            glUniformMatrix4fv(u_model_, 1, GL_FALSE, model.data());
        }
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);
        glUniform1i(u_tex_, 0);
        if (u_opacity_ >= 0) glUniform1f(u_opacity_, opacity);
        quad_.draw(a_pos_, a_uv_);
        return BlitResult::kBlitOk;
    }

    // Full-screen, fill blit (no per-clip placement) — for canvas→canvas passes
    // that have no intrinsic source aspect (transition-mixed output, etc.). The
    // identity model maps the unit quad to the full canvas.
    BlitResult blit_2d(uint32_t tex, float opacity) {
        static constexpr Mat4 kIdentity{1, 0, 0, 0, 0, 1, 0, 0,
                                        0, 0, 1, 0, 0, 0, 0, 1};
        return blit_2d_transformed(tex, opacity, kIdentity);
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
    // last `blit_2d_transformed`, sampling a partially- (or fully-) cleared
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
                          const EffectInstance& inst,
                          float u_time_seconds = 0.0f) {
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
        // Engine-injected span-relative time for time-driven effects (ADR-0046),
        // the exact analogue of a Transition's u_progress. Bound only if the
        // shader declares u_time; static effects simply omit the uniform.
        if (p->u_time >= 0) glUniform1f(p->u_time, u_time_seconds);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, src_tex);
        glUniform1i(p->u_tex, 0);
        quad_.draw(p->a_pos, p->a_uv);

        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glFlush();
        return dst;
    }

    // Two-sampler Transition substrate (ADR-0030, gl-transitions model). Each
    // side is rendered to its OWN canvas texture — `from` = outgoing, `to` =
    // incoming — premultiplied over transparent black with that side's effects
    // and aspect-fit baked in; run_transition then combines them through the
    // Definition's two-sampler shader. Because each side has a distinct target,
    // the two effect chains never alias the effect_tex_ ping-pong, so no
    // interleave dance is needed. Isolation over transparent black also keeps
    // lower tracks out of the mix; the combined result composites at opacity 1.
    //
    // begin_transition_side binds + clears the chosen side; resume_transition_
    // side rebinds it after an effect pass bounced the FB binding to 0.
    bool begin_transition_side(bool to) {
        if (!ensure_transition_sides()) return false;
        bind_side_(to);
        glDisable(GL_BLEND);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        return true;
    }
    void resume_transition_side(bool to) {
        bind_side_(to);
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    }

    // Combine the two side textures through `def`'s two-sampler program into the
    // dedicated transition target (trans_tex_), driven by `progress` ∈ [0,1] and
    // the instance's params (falling back to the Definition's defaults). The
    // shader writes every pixel, so blending is off. Returns the mixed texture,
    // or 0 on failure (the caller degrades to a hard cut, never a stall).
    uint32_t run_transition(const GLTransition& def, float progress,
                            const std::map<std::string, ParamValue>& params) {
        if (!ensure_transition_target()) return 0;
        TransProg* tp = get_transition_prog(def);
        if (!tp || !tp->program) return 0;

        glBindFramebuffer(GL_FRAMEBUFFER, trans_fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, trans_tex_, 0);
        glViewport(0, 0, out_w_, out_h_);
        glDisable(GL_BLEND);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        glUseProgram(tp->program);
        for (std::size_t i = 0; i < def.params.size(); ++i) {
            const GLint loc = (i < tp->param_locations.size())
                                  ? tp->param_locations[i] : -1;
            if (loc < 0) continue;
            const auto it = params.find(def.params[i].name);
            const ParamValue& pv = (it != params.end())
                                       ? it->second
                                       : def.params[i].default_value;
            gl_set_uniform(loc, pv);
        }
        if (tp->u_progress >= 0) glUniform1f(tp->u_progress, progress);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, from_tex_);
        glUniform1i(tp->u_from, 0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, to_tex_);
        glUniform1i(tp->u_to, 1);
        quad_.draw(tp->a_pos, tp->a_uv);
        glActiveTexture(GL_TEXTURE0);

        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDisable(GL_BLEND);
        glFlush();
        return trans_tex_;
    }

    // Copy an external (e.g. decoder-owned) 2D texture into a NEW texture this
    // FBO owns and keeps alive until teardown (ADR-0029 frozen-frame cache).
    // Used to snapshot a Transition's static boundary frame so it survives the
    // decode source's destruction (a decoded frame's lease dies with its
    // VideoTrackSource). Samples through the same passthrough comp program the
    // per-frame blit uses — proven cross-context against shared decoder
    // textures — into a native-size (w×h) target, so the dissolve aspect-fits
    // it identically to a live clip. Returns 0 on failure. ctx_ must be current.
    uint32_t copy_to_owned(uint32_t src, int w, int h) {
        if (!src || w <= 0 || h <= 0) return 0;
        GLuint dst = 0;
        glGenTextures(1, &dst);
        if (!dst) return 0;
        glBindTexture(GL_TEXTURE_2D, dst);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);

        if (!copy_fbo_) glGenFramebuffers(1, &copy_fbo_);
        glBindFramebuffer(GL_FRAMEBUFFER, copy_fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, dst, 0);
        glViewport(0, 0, w, h);
        glDisable(GL_BLEND);
        // `dst` was just allocated with undefined content (glTexImage2D nullptr);
        // clear it so any pixel the quad does not cover is black, never garbage.
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(program_);
        // program_ is kCompModelVertexShader: gl_Position = u_model * pos. EVERY
        // draw through it MUST set u_model (see blit_2d_transformed) — the uniform
        // is shared mutable state. Omitting it here left u_model at its stale/zero
        // value, collapsing the quad to a degenerate primitive that rasterised
        // nothing, so `dst` kept its undefined contents → the black / dithered
        // frozen boundary frame. Identity maps the unit quad to the full target.
        static constexpr float kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0,
                                                 0, 0, 1, 0, 0, 0, 0, 1};
        if (u_model_ >= 0) glUniformMatrix4fv(u_model_, 1, GL_FALSE, kIdentity);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, src);
        glUniform1i(u_tex_, 0);
        if (u_opacity_ >= 0) glUniform1f(u_opacity_, 1.0f);
        quad_.draw(a_pos_, a_uv_);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        // glFinish, NOT glFlush: `src` is a decode source's lease texture whose
        // ~TextureLease enqueues it to the GlTextureReaper the instant this
        // throwaway VideoTrackSource is destroyed (right after we return) — the
        // reaper then glDeleteTextures it on the next composite. glFlush only
        // submits our sampling of `src` into `dst`; it does NOT guarantee the
        // read completed. So the reaper could delete `src` mid-read → `dst`
        // snapshots garbage (the dithered/noisy frozen frame). This bit the
        // "last" boundary edge specifically: its copy has no subsequent GPU work
        // to drain the flush before the source dies, whereas the "first" edge is
        // saved by the next clip's open+decode. Finish here (one-time, non-
        // realtime prewarm — cost is irrelevant) so the snapshot is durable.
        glFinish();

        owned_copies_.push_back(dst);
        return dst;
    }

    void teardown() {
        if (!initialised_) return;
        ctx_.make_current();
        if (fbo_)     glDeleteFramebuffers(1, &fbo_);
        quad_.teardown();
        if (program_) glDeleteProgram(program_);
        if (out_tex_[0]) glDeleteTextures(kNumOutTex, out_tex_);
        for (int i = 0; i < kNumOutTex; ++i) out_tex_[i] = 0;
        for (auto& kv : effect_progs_) {
            if (kv.second.program) glDeleteProgram(kv.second.program);
        }
        effect_progs_.clear();
        for (auto& kv : trans_progs_) {
            if (kv.second.program) glDeleteProgram(kv.second.program);
        }
        trans_progs_.clear();
        if (effect_fbo_) glDeleteFramebuffers(1, &effect_fbo_);
        if (effect_tex_[0]) glDeleteTextures(1, &effect_tex_[0]);
        if (effect_tex_[1]) glDeleteTextures(1, &effect_tex_[1]);
        effect_fbo_ = effect_tex_[0] = effect_tex_[1] = 0;
        if (trans_fbo_) glDeleteFramebuffers(1, &trans_fbo_);
        if (trans_tex_) glDeleteTextures(1, &trans_tex_);
        trans_fbo_ = trans_tex_ = 0;
        if (side_fbo_) glDeleteFramebuffers(1, &side_fbo_);
        if (from_tex_) glDeleteTextures(1, &from_tex_);
        if (to_tex_)   glDeleteTextures(1, &to_tex_);
        side_fbo_ = from_tex_ = to_tex_ = 0;
        if (!owned_copies_.empty()) {
            glDeleteTextures(static_cast<GLsizei>(owned_copies_.size()),
                             owned_copies_.data());
            owned_copies_.clear();
        }
        if (copy_fbo_) glDeleteFramebuffers(1, &copy_fbo_);
        copy_fbo_ = 0;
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
        GLint               u_time  = -1;  // engine-injected span-relative sec (ADR-0046)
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
        ep.u_time  = glGetUniformLocation(prog, "u_time");
        ep.a_pos   = glGetAttribLocation(prog, "a_pos");
        ep.a_uv    = glGetAttribLocation(prog, "a_uv");
        ep.param_locations.reserve(def.params.size());
        for (const auto& d : def.params) {
            ep.param_locations.push_back(
                glGetUniformLocation(prog, d.name));
        }
        return &effect_progs_.emplace(def.name, std::move(ep)).first->second;
    }

    // One linked program per built-in Transition name (lazy, cached), mirroring
    // EffectProg but with TWO samplers (u_from/u_to) + the scalar u_progress.
    // param_locations is parallel to GLTransition::params (ADR-0030).
    struct TransProg {
        GLuint              program    = 0;
        GLint               u_from     = -1;
        GLint               u_to       = -1;
        GLint               u_progress = -1;
        GLint               a_pos      = -1;
        GLint               a_uv       = -1;
        std::vector<GLint>  param_locations;
    };

    TransProg* get_transition_prog(const GLTransition& def) {
        auto it = trans_progs_.find(def.name);
        if (it != trans_progs_.end()) return &it->second;
        GLuint prog = gl_build_program(kCompVertexShader, def.fragment_shader);
        if (!prog) return nullptr;
        TransProg tp;
        tp.program    = prog;
        tp.u_from     = glGetUniformLocation(prog, "u_from");
        tp.u_to       = glGetUniformLocation(prog, "u_to");
        tp.u_progress = glGetUniformLocation(prog, "u_progress");
        tp.a_pos      = glGetAttribLocation(prog, "a_pos");
        tp.a_uv       = glGetAttribLocation(prog, "a_uv");
        tp.param_locations.reserve(def.params.size());
        for (const auto& d : def.params) {
            tp.param_locations.push_back(glGetUniformLocation(prog, d.name));
        }
        return &trans_progs_.emplace(def.name, std::move(tp)).first->second;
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

    // Lazily create the transition target (one canvas-sized texture + FBO) used
    // by composite_dissolve to mix a clip pair over black before it is
    // composited onto the accumulator (ADR-0029). Distinct from the effect
    // ping-pong textures so a track_fx pass on the mixed result never aliases.
    bool ensure_transition_target() {
        if (trans_fbo_ && trans_tex_) return true;
        if (!trans_tex_) {
            glGenTextures(1, &trans_tex_);
            glBindTexture(GL_TEXTURE_2D, trans_tex_);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, out_w_, out_h_, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glBindTexture(GL_TEXTURE_2D, 0);
        }
        if (!trans_fbo_) glGenFramebuffers(1, &trans_fbo_);
        return trans_fbo_ != 0 && trans_tex_ != 0;
    }

    // Lazily create the two transition side targets (from = outgoing, to =
    // incoming), each canvas-sized and owned here, reused across frames. Distinct
    // from the effect ping-pong and the transition output so nothing aliases.
    bool ensure_transition_sides() {
        if (side_fbo_ && from_tex_ && to_tex_) return true;
        GLuint* texs[2] = {&from_tex_, &to_tex_};
        for (auto* t : texs) {
            if (*t) continue;
            glGenTextures(1, t);
            glBindTexture(GL_TEXTURE_2D, *t);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, out_w_, out_h_, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        glBindTexture(GL_TEXTURE_2D, 0);
        if (!side_fbo_) glGenFramebuffers(1, &side_fbo_);
        return side_fbo_ != 0 && from_tex_ != 0 && to_tex_ != 0;
    }
    void bind_side_(bool to) {
        glBindFramebuffer(GL_FRAMEBUFFER, side_fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, to ? to_tex_ : from_tex_, 0);
        glViewport(0, 0, out_w_, out_h_);
    }

    std::unordered_map<std::string, EffectProg> effect_progs_;
    std::unordered_map<std::string, TransProg>  trans_progs_;
    GLuint     effect_fbo_ = 0;
    GLuint     effect_tex_[2] = {0, 0};
    GLuint     trans_fbo_ = 0;
    GLuint     trans_tex_ = 0;
    GLuint     from_tex_  = 0;
    GLuint     to_tex_    = 0;
    GLuint     side_fbo_  = 0;
    // Owned snapshots of static Transition boundary frames (ADR-0029), plus the
    // FBO used to render the copies. Freed at teardown.
    GLuint              copy_fbo_ = 0;
    std::vector<GLuint> owned_copies_;

    bool              initialised_ = false;
    GlHeadlessContext ctx_;        // shared pbuffer ES3 context (issue 0023)
    GlQuad            quad_;       // shared full-screen quad VBO (issue 0023)
    GLuint     program_ = 0;
    GLint      u_tex_     = -1;
    GLint      u_opacity_ = -1;
    GLint      u_model_   = -1;
    GLint      a_pos_     = -1;
    GLint      a_uv_      = -1;
    GLuint     fbo_     = 0;
    // Ring-buffered composite output (issue 2 / step flash-black, and the
    // transition-scrub flash-black). The sink reads output_texture() from its
    // own GL context; if a later composite's glClear lands on the SAME texture
    // while the sink is still sampling it cross-context, the sink reads a
    // half-cleared (black) surface and flashes one black frame. A fixed ring
    // only lowers the odds — the sink and compositor run on unsynchronised
    // threads, so a sink stalled behind a cache-miss decode during an
    // aggressive scrub can be lapped and have its in-flight texture cleared.
    // The real guarantee is the handshake in begin(held_tex): it skips the
    // texture the sink reports it is actively presenting, so the in-flight
    // slot is never reused mid-draw. kNumOutTex only needs enough slots that a
    // free one always exists after skipping the in-flight + just-published
    // ones. (glFinish in end() still guarantees the producer's own render is
    // GPU-complete before present.)
    static constexpr int kNumOutTex = 4;
    GLuint     out_tex_[kNumOutTex] = {0, 0, 0, 0};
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

    // Timeline Filmstrip GPU renderer (ADR-0044): a second engine-owned output
    // window (the Filmstrip Surface) in the same shared-EGL group, tiling
    // Filmstrip Cache thumbnails. Started once EGL handles are known; the host's
    // window is stashed and (re)applied through it. v1 clears a debug colour.
    // Double-buffer (AVF-Demo ADR-0007): two renderers/windows per BAND, one
    // DISPLAYED and one SPARE. The host pre-renders the next Filmstrip Anchor into
    // the spare and swaps flash-free. Each renderer tiles around its own
    // film_center_ns[k].
    //
    // Two BANDS (ADR-0044 addendum): the Main band (main video track, one row) and
    // the Overlay band (all 画中画/PiP lanes, tiled per lane row). Index layout:
    // k=0,1 → Main band A/B; k=2,3 → Overlay band A/B. `band = k / 2`. Total 4
    // surfaces regardless of overlay-lane count (per-region, not per-lane).
    static constexpr int    kFilmBuffers = 4;
    static constexpr int    kFilmBandMain    = 0;
    static constexpr int    kFilmBandOverlay = 1;
    FilmstripRenderer       filmstrip_renderer[kFilmBuffers];
    void*                   filmstrip_window[kFilmBuffers] = {nullptr, nullptr,
                                                              nullptr, nullptr};
    std::function<void(int64_t)> filmstrip_present_cb;   // Anchor Presented sink
    void ensure_filmstrip_renderer() {
        if (!(egl_display && egl_share)) return;
        for (int k = 0; k < kFilmBuffers; ++k) {
            filmstrip_renderer[k].start(egl_display, egl_share);
        }
        if (!film_builder_set) {
            for (int k = 0; k < kFilmBuffers; ++k) {
                filmstrip_renderer[k].set_frame_builder(
                    [this, k](int w, int h, std::vector<FilmstripQuad>& out,
                              int64_t& anchor_out) {
                        build_filmstrip_quads(k, w, h, out, anchor_out);
                    });
                filmstrip_renderer[k].set_present_callback([this, k](int64_t anchor) {
                    AVF_INFO(TAG, "[%s] filmstrip presented[%d] anchor=%lldms",
                             name.c_str(), k,
                             static_cast<long long>(anchor / 1'000'000));
                    std::function<void(int64_t)> cb;
                    {
                        std::lock_guard<std::mutex> lk(film_view_mu_);
                        cb = filmstrip_present_cb;
                    }
                    if (cb) cb(anchor);
                });
            }
            film_builder_set = true;
        }
    }

    // Project Resolution (ADR-0016): the composition canvas size. 0 = unset, so
    // the fixed default applies (resolve_project_resolution). Set by the Editor
    // before/at prepare and by the export path; the FBO is rebuilt if it changes.
    int  proj_set_w_ = 0;
    int  proj_set_h_ = 0;

    // Open Tracks in z-order (index 0 = bottom, back() = top).
    std::vector<PerTrack>           tracks;
    std::unique_ptr<CompositorFbo>  fbo;  // lazy-init on first non-black frame

    // Text Pass (ADR-0036). Default font bytes + the GL rasterizer that turns a
    // Text Clip's TextSpec into one premultiplied RGBA texture, injected as that
    // track's per-frame source before synthesis. Both lazy: text_pass_ is built
    // on first text render, sharing the CompositorFbo's GL context.
    std::vector<unsigned char>      font_bytes_;
    std::unique_ptr<TextPass>       text_pass_;

    // Image Pass (CONTEXT "Image Clip"). The GL decoder that turns an Image
    // Clip's file into one premultiplied RGBA texture, injected as that track's
    // per-frame source before synthesis — the still-clip twin of the Text Pass.
    // Lazy: built on first image render, sharing the CompositorFbo's GL context.
    std::unique_ptr<ImagePass>      image_pass_;

    // Replace `frames[i]` with the Text Pass picture for any track whose ACTIVE
    // clip at `grid_t` is a Text Clip (ADR-0036). Runs after the per-track frame
    // is pulled (the pump yields black for a Text Clip — no decodable source)
    // and before synthesis, so the rendered text flows through the ordinary
    // Layout/opacity/composite path exactly like a decoded frame. Requires the
    // FBO (canvas size + shared GL context); a no-op if no font is registered.
    bool clip_active_at(const PlacedClipMap& p, ClockTime grid_t) const {
        return p.contains(grid_t);
    }

    // Pre-warm the Text Pass at cold open (ADR-0036): build the FontFace + GL
    // programs now, while the rebuild spinner is already up, so the user's FIRST
    // typed character doesn't pay the ~30ms font-parse + shader-compile spike on
    // the render thread. A no-op without a font; cheap (idempotent) if the kept-
    // alive text_pass_ survived an in-place reconcile.
    void prewarm_text() {
        if (font_bytes_.empty()) return;
        if (!ensure_fbo() || !fbo->make_current()) return;
        if (!text_pass_) text_pass_ = std::make_unique<TextPass>();
        if (text_pass_->prewarm(font_bytes_))
            AVF_INFO(TAG, "[%s] text pass prewarmed", name.c_str());
    }

    void inject_text_frames(ClockTime grid_t, std::vector<CachedFrame>& frames) {
        if (font_bytes_.empty()) return;
        bool any = false;
        for (size_t i = 0; i < tracks.size() && i < frames.size(); ++i) {
            const auto& pt = tracks[i];
            for (size_t j = 0; j < pt.clips.size(); ++j) {
                if (pt.clips[j].text.content.empty()) continue;
                if (j >= pt.placed.size() ||
                    !clip_active_at(pt.placed[j], grid_t)) {
                    continue;
                }
                any = true;
                break;
            }
        }
        if (!any) return;
        if (!ensure_fbo() || !fbo->make_current()) return;
        if (!text_pass_) text_pass_ = std::make_unique<TextPass>();
        const int cw = fbo->output_width();
        const int ch = fbo->output_height();
        for (size_t i = 0; i < tracks.size() && i < frames.size(); ++i) {
            const auto& pt = tracks[i];
            for (size_t j = 0; j < pt.clips.size(); ++j) {
                if (pt.clips[j].text.content.empty()) continue;
                if (j >= pt.placed.size() ||
                    !clip_active_at(pt.placed[j], grid_t)) {
                    continue;
                }
                // Per-glyph animation (issue 0038): pass `text_anim` plus the
                // clip-relative time so the Text Pass can phase-shift each
                // glyph's local curve. Empty TextAnim collapses to the
                // ADR-0036 §8 cache fast path inside TextPass::render. Clamp to
                // 0 so the floor-snapped landing frame (grid_t just before the
                // raw start) plays the entry animation from its first Keyframe.
                const int64_t rel_ns =
                    (grid_t - pt.placed[j].timeline_start()).nanoseconds();
                const ClockTime clip_rel_t(rel_ns > 0 ? rel_ns : 0);
                // Supersample the text raster to the clip's on-screen Layout
                // scale (ADR-0034): the composite magnifies this texture by the
                // clip's scale, so rasterising at a fixed em then scaling up goes
                // soft. Take the max over any scale animation so the peak frame
                // stays crisp, then quantise to 0.5 steps and cap at 10x to bound
                // texture memory and cache churn (a continuous pinch lands on a
                // small set of buckets, not a new texture per delta).
                //
                // The FLOOR also supersamples *unscaled* text: the MSDF coverage
                // edge is ~1 texel wide, so a higher em shrinks the edge's
                // fraction of a thin small stroke — small text reads as crisp as
                // enlarged text. The MSDF gen cost is unchanged by render_scale
                // and the per-miss GPU fill is single-digit ms (cached after), so
                // a high floor is ~free for short titles; TextPass clamps it down
                // to GL_MAX_TEXTURE_SIZE so a long line can never over-allocate.
                constexpr float kMinTextSupersample = 8.0f;
                constexpr float kMaxTextSupersample = 10.0f;
                float rscale = pt.clips[j].scale;
                for (const auto& k : pt.clips[j].scale_curve.keys())
                    if (k.value > rscale) rscale = k.value;
                if (rscale < kMinTextSupersample) rscale = kMinTextSupersample;
                if (rscale > kMaxTextSupersample) rscale = kMaxTextSupersample;
                rscale = std::ceil(rscale * 2.0f) * 0.5f;
                CachedFrame tf = text_pass_->render(
                    pt.clips[j].text, pt.clips[j].text_anim, clip_rel_t,
                    cw, ch, font_bytes_, rscale);
                if (tf.texture != 0) {
                    tf.pts    = grid_t;
                    frames[i] = std::move(tf);
                }
                break;  // one active clip per track
            }
        }
    }

    // Replace `frames[i]` with the Image Pass picture for any track whose ACTIVE
    // clip at `grid_t` is an Image Clip (CONTEXT "Image Clip") — the still-clip
    // twin of inject_text_frames. The pump yields black for an Image Clip (no
    // decodable source, like a Text Clip), and the decoded image overwrites it
    // here so it flows through the ordinary Layout/opacity/composite path. Same
    // frame-aligned activation gate; a no-op when no track has an active image.
    void inject_image_frames(ClockTime grid_t, std::vector<CachedFrame>& frames) {
        bool any = false;
        for (size_t i = 0; i < tracks.size() && i < frames.size(); ++i) {
            const auto& pt = tracks[i];
            for (size_t j = 0; j < pt.clips.size(); ++j) {
                if (pt.clips[j].image.uri.empty()) continue;
                if (j >= pt.placed.size() ||
                    !clip_active_at(pt.placed[j], grid_t)) {
                    continue;
                }
                any = true;
                break;
            }
        }
        if (!any) return;
        if (!ensure_fbo() || !fbo->make_current()) return;
        if (!image_pass_) image_pass_ = std::make_unique<ImagePass>();
        for (size_t i = 0; i < tracks.size() && i < frames.size(); ++i) {
            const auto& pt = tracks[i];
            for (size_t j = 0; j < pt.clips.size(); ++j) {
                if (pt.clips[j].image.uri.empty()) continue;
                if (j >= pt.placed.size() ||
                    !clip_active_at(pt.placed[j], grid_t)) {
                    continue;
                }
                CachedFrame imf = image_pass_->render(pt.clips[j].image);
                if (imf.texture != 0) {
                    imf.pts   = grid_t;
                    frames[i] = std::move(imf);
                }
                break;  // one active clip per track
            }
        }
    }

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

    // Queries the composite output texture the sink is CURRENTLY presenting
    // (0 when idle), so execute_plan's ring reuse skips that slot and never
    // clears a texture mid-blit (the transition-scrub black flash). Set by the
    // editor to poll AndroidGLVideoSink::presenting_texture(); unset = 0 = no
    // constraint (host tests, export).
    std::function<uint32_t()>       held_texture_query;

    // Scrub Window state (ADR-0015). The Compositor is the single owner of
    // the timeline-time window state and fans it out to each VideoTrack on
    // start_pumps and on every setter. Defaults match VideoTrack's so a
    // pre-start_pumps configuration does not regress when the pumps come up.
    int64_t  scrub_center_tl_ns      = 0;
    int64_t  scrub_dense_span_ns     = 10'000'000'000LL;
    int64_t  scrub_dense_interval_ns = 100'000'000LL;
    int64_t  scrub_coarse_interval_ns = 1'000'000'000LL;
    // 1 GiB (was 512 MiB): affords a denser (≤0.5s) resident coarse grid so a
    // medium-speed scrub steps through proxies at a smooth rate instead of the
    // ~1-3fps of a 1s grid. run_coarse_prepass keeps the grid within a fraction of
    // THIS budget and widens the interval for long timelines so it never OOMs.
    std::size_t scrub_byte_budget     = static_cast<std::size_t>(1024) * 1024 * 1024;
    // Fill activity gate (B-strict, ADR-0015): true = paused/track-just-opened
    // (run the scrub sweep), false = playing (close scrub fill source). Pumps
    // start PAUSED, so default true matches the post-start_pumps state.
    bool     scrub_fill_active        = true;
    // Filmstrip fill stays active during playback so timeline thumbnails keep
    // updating while the playhead scrolls (independent of scrub_fill_active).
    bool     film_fill_active         = true;
    bool scrub_fills_yielded = false;
    bool is_playing          = false;

    // Filmstrip view state (ADR-0044). Like the Scrub Window state, the
    // Compositor owns it and fans it out to each VideoTrack. The host pushes the
    // currently VISIBLE timeline range; the Ladder rung is derived from px/sec.
    // Zero range (hi<=lo) disables Filmstrip fill (the default until the host
    // reports a view).
    int64_t  film_view_lo_ns  = 0;
    int64_t  film_view_hi_ns  = 0;
    int64_t  film_rung_ns     = 1'000'000'000LL;   // 1s until the host reports px/sec
    // Guards the render-position inputs for the Filmstrip render thread's build
    // (its only cross-thread reader): the zoom (px/sec) and the live center. The
    // build derives the visible window from the LIVE playhead + px/sec (the
    // timeline is fixed-center), NOT from the debounced film_view_lo/hi — those
    // drive the (expensive) fill and are debounced by the host, which would make
    // the tiling stutter behind the finger during a scrub. Rendering follows the
    // playhead every seek tick (set_playhead/seek invalidate the renderer), so it
    // tracks the finger 1:1 while fill stays coarse.
    std::mutex film_view_mu_;
    double     film_px_per_sec = 0.0;   // host timeline zoom (px per second)
    // Timeline-ns the Filmstrip Surface CENTRE maps to — a low-frequency ANCHOR,
    // NOT the live playhead. The strip is rendered once per anchor spanning a band
    // WIDER than the viewport (the host makes the Surface ~3× the visible width);
    // the host then scrolls it under the ruler with a Compose translation keyed on
    // the LIVE playhead, so thumbnails + ruler share one position source and one
    // window frame (no cross-path drift/jitter — AVF-Demo ADR-0007). The host
    // re-anchors (set_filmstrip_anchor) only when the playhead nears the edge of the
    // rendered span or the zoom changes; set_playhead/seek no longer touch this.
    // One per double-buffer target (index matches filmstrip_renderer[k]).
    int64_t    film_center_ns[kFilmBuffers] = {0, 0, 0, 0};
    bool       film_builder_set = false;

    // Overlay Filmstrip Band layout (ADR-0044 addendum). The host owns overlay-lane
    // placement, so it pushes, per overlay track, its row rect within the Overlay
    // Surface: y (top, px) + h (px). build_filmstrip_quads tiles that track's
    // thumbnails into [y, y+h). Guarded by film_view_mu_ (read on the render
    // thread, written by the host via set_filmstrip_overlay_layout).
    struct OverlayLane {
        std::string track_id;
        float       y = 0.0f;
        float       h = 0.0f;
    };
    std::vector<OverlayLane> film_overlay_lanes_;

    // Filmstrip render-thread frame builder (ADR-0044): tile the MAIN video track
    // (tracks.front(), z0) across the surface width. The Filmstrip Surface spans
    // the full timeline width over the video band, so the visible range [lo,hi]
    // maps linearly onto [0,surf_w]; each pixel column → timeline → the track's
    // nearest thumbnail (filmstrip_sample). Cells step at the sampled frame's
    // aspect so they tile naturally (剪映); a gap or not-yet-filled clip yields no
    // quad and the neutral background shows. Runs on the render thread with the GL
    // context current; tracks.front() is stable post start_pumps (close() stops
    // the renderer BEFORE clearing tracks), so no extra lock is needed on it.
    // Ask the Filmstrip renderer to re-tile because the playhead moved. No-op
    // until a zoom (px/sec) has been reported, so playback/seek before the host
    // opens the filmstrip view stays free. Called from every seek tick.
    void invalidate_filmstrip(int k) {
        bool have_view;
        {
            std::lock_guard<std::mutex> lk(film_view_mu_);
            have_view = film_px_per_sec > 0.0;
        }
        if (have_view && k >= 0 && k < kFilmBuffers)
            filmstrip_renderer[k].invalidate();
    }

    PerTrack* find_track_by_id(const std::string& id) {
        for (auto& t : tracks) if (t.id == id) return &t;
        return nullptr;
    }

    // Tile ONE track's Filmstrip Cache thumbnails into the surface row
    // [y0, y0+band_h) of a `surf_w`-wide band, centred on `center` at `pps`.
    // Shared by the Main band (one full-height row) and each Overlay band lane
    // (its own row) — see build_filmstrip_quads. The `center`/`pps` math and the
    // fixed-cell tiling are identical; only the vertical rect (y0/band_h) and the
    // source pump differ.
    void tile_band(VideoTrackPump& pump, int64_t center, double pps, int surf_w,
                   float y0, float band_h, std::vector<FilmstripQuad>& out) {
        if (band_h <= 0.0f) return;
        const double  ns_per_px = 1'000'000'000.0 / pps;
        const int64_t half_ns   = static_cast<int64_t>(surf_w * 0.5 * ns_per_px);
        const int64_t lo        = center - half_ns;
        const int64_t hi        = center + half_ns;

        // DISPLAY cell width is fixed (~剪映), DECOUPLED from the decode ladder
        // (`rung`). The ladder only controls how many DISTINCT thumbnails get
        // decoded; here we tile fixed-width cells so a portrait clip shows a few
        // wide frames instead of a dense ribbon, and the width no longer jumps
        // with the ladder's power-of-two rung buckets. Adjacent cells may resolve
        // to the same cached thumbnail (coarser rung) — fine, they just repeat.
        constexpr float kDisplayCellPx = 120.0f;
        const int64_t   cell_ns = static_cast<int64_t>(kDisplayCellPx * ns_per_px);
        if (cell_ns <= 0) return;
        const float     cell_px = kDisplayCellPx;

        // Anchor cells to fixed TIMELINE-time slots (multiples of cell_ns) and draw
        // at playhead-relative x — so as the playhead moves each cell slides 1:1
        // while its (time-locked) image stays put (CapCut). pps is constant within
        // a scroll, so the slot grid is stable until a zoom.
        int64_t t0 = (lo / cell_ns) * cell_ns;
        if (lo < 0 && lo % cell_ns != 0) t0 -= cell_ns;  // floor toward -inf
        if (t0 < 0) t0 = 0;                               // no thumbnails before t=0

        int guard = 0;
        auto sample_at = [&](int64_t t, CachedFrame& f,
                             int64_t& clip_lo, int64_t& clip_hi) -> bool {
            clip_lo = INT64_MIN;
            clip_hi = INT64_MAX;
            return pump.filmstrip_sample(ClockTime{t}, f, &clip_lo, &clip_hi) &&
                   f.texture && f.height > 0 && f.width > 0;
        };
        for (int64_t tk = t0; tk < hi && guard++ < 8192; tk += cell_ns) {
            const int64_t slot_end = tk + cell_ns;
            // A fixed-width slot can STRADDLE a clip boundary (e.g. a Freeze split
            // makes the covering clip change partway through the slot). Walk the
            // slot in sub-segments split at each clip edge and draw EVERY clip's
            // portion — the old code sampled the slot ONCE and clamped to a single
            // clip, leaving the other side of the boundary an undrawn sliver (the
            // "接缝黑条" at a Freeze's two edges). The crop stays mapped to the FULL
            // slot [tk, slot_end) so each image is still time-locked to its slot.
            int64_t sub      = tk;
            int     subguard = 0;
            while (sub < slot_end && sub < hi && subguard++ < 8) {
                CachedFrame f;
                int64_t clip_lo = INT64_MIN, clip_hi = INT64_MAX;
                // Sample the clip covering `sub`, probing in order:
                //   1) sub          — the normal case,
                //   2) sub+1         — `sub` sits exactly on a clip boundary,
                //   3) slot_end-1    — the slot's HEAD is empty but a clip STARTS
                //      partway through it. This is the common case for an overlay /
                //      画中画 clip that begins mid-timeline (the main track starts at
                //      t=0 so its first slot is never head-empty). Without this tail
                //      probe the whole straddling slot was `break`-skipped, leaving
                //      the clip's leading cell an undrawn dark strip just right of its
                //      left edge. seg_lo below clamps to clip_lo, so we draw only the
                //      [clip_lo, slot_end) part and leave the empty head as background.
                int64_t nudge = sub + 1;
                if (nudge > slot_end - 1) nudge = slot_end - 1;
                if (!sample_at(sub, f, clip_lo, clip_hi) &&
                    !sample_at(nudge, f, clip_lo, clip_hi) &&
                    !sample_at(slot_end - 1, f, clip_lo, clip_hi)) {
                    break;   // gap / unfilled here → background shows through
                }
                int64_t seg_lo = sub < clip_lo ? clip_lo : sub;
                int64_t seg_hi = slot_end < clip_hi ? slot_end : clip_hi;
                if (seg_hi <= seg_lo) {   // boundary landed before `sub`: step past
                    sub = clip_hi > sub ? clip_hi : slot_end;
                    continue;
                }

                float x0 = static_cast<float>((seg_lo - lo) / ns_per_px);
                float x1 = static_cast<float>((seg_hi - lo) / ns_per_px);
                // 剪映-style clip SEAM: inset a few surface-px at a TRUE clip edge
                // (seg touches clip_lo / clip_hi) so the dark timeline background
                // shows through as a thin gap that visually separates adjacent
                // clips. Fires ONLY at clip boundaries — interior slot splits
                // (seg_hi==slot_end, seg_lo==slot start) keep the strip continuous.
                // Constant px (not ns) so the gap is zoom-stable after a re-tile.
                constexpr float kClipSeamHalfPx = 4.0f;   // ~5px total between clips
                if (seg_lo == clip_lo) x0 += kClipSeamHalfPx;   // clip's left edge
                if (seg_hi == clip_hi) x1 -= kClipSeamHalfPx;   // clip's right edge
                if (x1 - x0 < 0.5f) { sub = seg_hi; continue; }  // sliver eaten by seam
                FilmstripQuad q;
                q.texture = f.texture;
                q.lease   = f.texture_lease;
                q.dst_x   = x0;
                q.dst_y   = y0;
                q.dst_w   = x1 - x0;
                q.dst_h   = band_h;
                // Centre-crop the frame to fill the FULL slot, then keep the
                // sub-range that survived the clip clamp — so a boundary sub-cell
                // shows the correct slice instead of re-stretching the frame.
                const float src_aspect  = static_cast<float>(f.width) /
                                          static_cast<float>(f.height);
                const float cell_aspect = cell_px / band_h;
                float cu0 = 0.0f, cu1 = 1.0f, cv0 = 0.0f, cv1 = 1.0f;
                if (src_aspect > cell_aspect) {           // source wider → crop sides
                    const float m = (1.0f - cell_aspect / src_aspect) * 0.5f;
                    cu0 = m;  cu1 = 1.0f - m;
                } else {                                  // source taller → crop top/bottom
                    const float m = (1.0f - src_aspect / cell_aspect) * 0.5f;
                    cv0 = m;  cv1 = 1.0f - m;
                }
                // Map the surviving [seg_lo,seg_hi] fraction of the full slot into
                // the horizontal crop window so the image stays time-locked.
                const float fx0 = static_cast<float>(seg_lo - tk) / cell_ns;
                const float fx1 = static_cast<float>(seg_hi - tk) / cell_ns;
                q.u0 = cu0 + (cu1 - cu0) * fx0;
                q.u1 = cu0 + (cu1 - cu0) * fx1;
                q.v0 = cv0;
                q.v1 = cv1;
                out.push_back(std::move(q));

                sub = seg_hi;   // continue with the next clip's portion of this slot
            }
        }
    }

    // Build the quad list for Filmstrip renderer `k`. Tiles centred on the
    // low-frequency ANCHOR (film_center_ns[k]), NOT the live playhead: the surface
    // centre (surf_w/2) maps to the anchor, and the HOST scrolls it under the ruler
    // with a Compose translation keyed on the live playhead — so the strip stays
    // frame-locked without this thread re-tiling per seek tick. Re-tiling happens
    // only on re-anchor (set_filmstrip_anchor) or a zoom/fill change
    // (set_filmstrip_view). See AVF-Demo ADR-0007.
    //
    // `band = k / 2` (ADR-0044 addendum): band 0 (k=0,1) is the Main band — the
    // main video track filling the whole surface height; band 1 (k=2,3) is the
    // Overlay band — every host-declared overlay lane tiled into its own row rect
    // (film_overlay_lanes_). Both bands share `pps` (zoom/scroll stay lockstep) but
    // carry their own anchor per k.
    void build_filmstrip_quads(int k, int surf_w, int surf_h,
                               std::vector<FilmstripQuad>& out,
                               int64_t& anchor_out) {
        if (surf_w <= 0 || surf_h <= 0) return;
        double  pps;
        int64_t center;
        std::vector<OverlayLane> lanes;
        {
            std::lock_guard<std::mutex> lk(film_view_mu_);
            pps    = film_px_per_sec;
            center = film_center_ns[k];
            lanes  = film_overlay_lanes_;
        }
        if (pps <= 0.0) return;
        // Report the Filmstrip Anchor this band is tiled around so the renderer can
        // signal Anchor Presented after the swap (host double-buffer, ADR-0007).
        anchor_out = center;

        const int band = k / 2;
        if (band == kFilmBandMain) {
            if (tracks.empty() || !tracks.front().pump) return;
            tile_band(*tracks.front().pump, center, pps, surf_w, 0.0f,
                      static_cast<float>(surf_h), out);
            return;
        }
        // Overlay band: each host-supplied lane → its track's thumbnails at its own
        // row rect. A lane the host places off-surface simply tiles outside
        // [0,surf_h) and is clipped; the surface count stays constant (one band).
        for (const auto& ln : lanes) {
            PerTrack* pt = find_track_by_id(ln.track_id);
            if (pt && pt->pump)
                tile_band(*pt->pump, center, pps, surf_w, ln.y, ln.h, out);
        }
    }
    // Latest playhead reported by set_playhead, in timeline-ns. Tracked here
    // (and not just forwarded to the pumps) so pause() can snap the Scrub
    // Window center onto the live playhead — otherwise a play 0s → 60s →
    // pause sequence would cache around the last seek (0s) rather than
    // around where the user actually stopped (60s).
    int64_t  playhead_tl_ns           = 0;

    // Composition Rate frame duration (ns), pushed by the Editor. Frame-aligns
    // each clip's START in the render plan + Text Pass so a clip placed at a raw,
    // sub-frame playhead (e.g. a Text Clip added while paused) is active from the
    // grid frame its start falls in, matching the floor-snapped paused landing
    // (ADR-0016). 0 = no quantisation. Default 30fps until the Editor sets it.
    int64_t  frame_dur_ns_            = 33'333'333;

    // Global Effect Track spans (issue 0017). Applied to the composited frame
    // while timeline-time is inside a span.
    std::vector<EffectSpan>         effect_spans;

    // Boundary Transitions (ADR-0029). Resolved to track indices + SynthTransition
    // inputs in synthesise_plan; the executor blends the 2-clip TrackRenderItem.
    std::vector<Transition>         transitions;

    // Frozen boundary-frame cache (ADR-0029). A Transition's partner is a STATIC
    // frame (incoming clip's first / outgoing clip's last); we snapshot it ONCE
    // into a Compositor-owned GL texture (CompositorFbo::copy_to_owned) at a
    // non-realtime point (prewarm_transitions, before pumps start / before the
    // export loop) and only ever READ it from the composite path. So play / seek
    // / step / export never decode on the composite thread — no stall, ever.
    // A miss (e.g. prewarm failed, or after a resolution rebuild dropped the
    // textures) degrades to a hard cut, never a block. Key packs
    // (track_index, clip_index, first-edge); textures are owned by CompositorFbo.
    struct FrozenEntry { uint32_t tex = 0; int w = 0; int h = 0; };
    std::unordered_map<int64_t, FrozenEntry> frozen_cache;

    static int64_t frozen_key(int track_index, int clip_index, bool first) {
        return (static_cast<int64_t>(track_index) << 40) |
               (static_cast<int64_t>(clip_index) << 8) |
               (first ? 1 : 0);
    }

    // Ensure the FBO exists at the current Project Resolution, rebuilding it if
    // the resolution changed. The canvas is the project size (explicit or the
    // fixed default), not derived from any source frame (ADR-0016).
    bool ensure_fbo() {
        const CanvasSize cs = resolve_project_resolution(proj_set_w_, proj_set_h_);
        if (fbo && fbo->ready() &&
            fbo->output_width() == cs.width &&
            fbo->output_height() == cs.height) {
            return true;
        }
        // Rebuilding (resolution change) destroys the old FBO's GL context and
        // with it the owned frozen-frame snapshots (ADR-0029); drop the cache so
        // we never sample a dangling texture. Transitions degrade to a hard cut
        // until re-prewarmed (rare; resolution rarely changes mid-prepared).
        if (fbo) frozen_cache.clear();
        fbo = std::make_unique<CompositorFbo>();
        if (!fbo->init(egl_display, egl_share, egl_config, cs.width, cs.height)) {
            fbo.reset();
            return false;
        }
        return true;
    }

    // Build ONE track: stash its clips (sorted) + the index-aligned PlacedClipMap,
    // create + open its VideoTrack on the shared GL context. Shared by open() and
    // reconcile()'s additive track-add (ADR-0041). `index` only names the track
    // for logs. The pump is NOT attached here — start_pumps (cold) or
    // start_pump_for (reconcile add) does that once the track is open.
    Result<void> build_track(PerTrack& pt, const std::string& id,
                             std::vector<TrackClip> tclips, size_t index) {
        pt.id    = id;
        pt.clips = std::move(tclips);
        std::sort(pt.clips.begin(), pt.clips.end(),
                  [](const TrackClip& a, const TrackClip& b) {
                      return a.timeline_start < b.timeline_start;
                  });
        pt.placed.clear();
        pt.placed.reserve(pt.clips.size());
        for (const auto& c : pt.clips) {
            if (c.still_duration.is_valid() && c.still_duration.nanoseconds() > 0) {
                const ClockTime still = c.timeline_duration.is_valid()
                                        ? c.timeline_duration
                                        : c.still_duration;
                pt.placed.emplace_back(PlacedClipMap::freeze(
                    c.source_in, still, c.timeline_start));
            } else {
                pt.placed.emplace_back(c.source_in, c.source_out, c.speed,
                                       c.timeline_start, c.timeline_duration);
            }
        }
        pt.track = std::make_unique<VideoTrack>(
            name + ".track" + std::to_string(index) + "[" + id + "]");
        pt.track->set_clips(pt.clips);
        pt.track->set_shared_egl_context(egl_display, egl_share, egl_config);
        return pt.track->open();
    }

    // Attach + start ONE pump over an already-built (open) track — the reconcile
    // additive-add path (ADR-0041), mirroring start_pumps' per-track body so a
    // freshly added track behaves exactly like one brought up at open() time.
    Result<void> start_pump_for(PerTrack& pt, size_t index) {
        if (!pt.track) {
            return fail(ErrorCode::InvalidState, "Compositor: track already moved");
        }
        pt.pump = std::make_unique<VideoTrackPump>(
            std::move(pt.track),
            name + ".pump" + std::to_string(index) + "[" + pt.id + "]");
        if (frame_ready_cb) pt.pump->set_frame_ready_callback(frame_ready_cb);
        if (auto rc = pt.pump->start(); !rc) {
            pt.pump.reset();
            return rc;
        }
        pt.pump->set_scrub_byte_budget(scrub_byte_budget);
        pt.pump->set_scrub_geometry(scrub_dense_span_ns, scrub_dense_interval_ns,
                                    scrub_coarse_interval_ns);
        pt.pump->set_scrub_center(ClockTime{scrub_center_tl_ns});
        pt.pump->set_scrub_fill_active(scrub_fill_active);
        pt.pump->set_filmstrip_fill_active(film_fill_active);
        pt.pump->set_filmstrip_view(ClockTime{film_view_lo_ns},
                                    ClockTime{film_view_hi_ns}, film_rung_ns);
        return ok();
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

    // Non-blocking lookup of a prewarmed frozen boundary frame (ADR-0029). Pure
    // cache read — NEVER decodes — so it is safe on the realtime composite
    // thread (play / seek / step). A miss returns false and the caller renders
    // the live clip only (a hard cut), never a stall. The texture is owned by
    // CompositorFbo for the session.
    bool fetch_frozen_frame(int track_index, int clip_index, bool first,
                            CachedFrame& out) const {
        const auto it = frozen_cache.find(frozen_key(track_index, clip_index,
                                                      first));
        if (it == frozen_cache.end() || it->second.tex == 0) return false;
        out = CachedFrame{};
        out.texture = it->second.tex;
        out.width   = it->second.w;
        out.height  = it->second.h;
        out.black   = false;
        return true;
    }

    // Decode every Transition's static boundary frames ONCE and snapshot them
    // into Compositor-owned textures (ADR-0029). Runs at a NON-realtime point
    // (before preview pumps start / before the export loop), so the realtime
    // composite never has to decode. Blocking here is fine — it is one-time
    // setup, before the first presented frame. Idempotent per (track,clip,edge).
    void prewarm_transitions() {
        if (transitions.empty()) return;
        if (!ensure_fbo() || !fbo->make_current()) return;

        // WHICH frames to prewarm is a pure decision — delegated to the
        // host-tested core (plan_prewarm_targets); the executor only resolves
        // authored track ids to indices, then decodes + snapshots each target.
        std::vector<SynthTransition> resolved;
        resolved.reserve(transitions.size());
        for (const auto& t : transitions) {
            const std::string tid = normalize_track_id(t.track_id);
            int ti = -1;
            for (size_t i = 0; i < tracks.size(); ++i) {
                if (tracks[i].id == tid) { ti = static_cast<int>(i); break; }
            }
            if (ti < 0) continue;
            SynthTransition s;
            s.track_index      = ti;
            s.after_clip_index = static_cast<int>(t.after_clip_index);
            s.duration         = t.duration;
            resolved.push_back(s);
        }
        std::vector<int> clip_counts(tracks.size());
        for (size_t i = 0; i < tracks.size(); ++i) {
            clip_counts[i] = static_cast<int>(tracks[i].clips.size());
        }
        for (const auto& tgt : plan_prewarm_targets(resolved, clip_counts)) {
            prewarm_one(tgt.track_index, tgt.clip_index, tgt.first);
        }
    }

    // Decode one clip's edge frame with a throwaway source and snapshot it into
    // an owned texture. The source is destroyed at scope exit; the snapshot
    // (copy_to_owned) keeps the pixels in a Compositor-owned texture. ADR-0029.
    void prewarm_one(int track_index, int clip_index, bool first) {
        const int64_t key = frozen_key(track_index, clip_index, first);
        if (frozen_cache.count(key)) return;  // already warmed
        auto& pt = tracks[track_index];
        if (clip_index < 0 || clip_index >= (int)pt.clips.size()) return;

        VideoTrackSource src(name + ".frozen[" + std::to_string(track_index) +
                             "." + std::to_string(clip_index) + "]");
        src.set_source_url(pt.clips[clip_index].source_uri);
        src.set_shared_egl_context(egl_display, egl_share, egl_config);
        if (auto rc = src.open(); !rc) {
            AVF_WARN(TAG, "[%s] prewarm: open clip %d failed: %s", name.c_str(),
                     clip_index, rc.error().message().c_str());
            return;
        }
        const TrackClip& c = pt.clips[clip_index];
        // Last in-range frame: get_frame_at returns the floor frame (pts <= t),
        // and a clip's frames have pts < source_out, so source_out lands on it.
        const ClockTime at = first
                                 ? c.source_in
                                 : (c.source_out.is_valid() ? c.source_out
                                                            : c.source_in);
        CachedFrame f;
        // force_decode=true: skip get_frame_at's cache-HIT fast path, which
        // returns immediately WITHOUT the cross-context glFinish the MISS path
        // does. The boundary "first" edge (source_in) otherwise hits the frame
        // open() pre-decoded — and copy_to_owned then snapshots it from the
        // Compositor's context before that render completed → a dark/dithered
        // frozen frame. Forcing the decode path guarantees the finish() sync
        // (one-time, non-realtime prewarm — the extra decode cost is irrelevant).
        if (auto rc = src.get_frame_at(at, f, /*force_decode=*/true); !rc || f.texture == 0) {
            AVF_WARN(TAG, "[%s] prewarm: decode clip %d edge %s failed",
                     name.c_str(), clip_index, first ? "first" : "last");
            return;
        }
        // Re-assert our context (the source decoded on its own) before the copy.
        if (!fbo->make_current()) return;
        const uint32_t owned = fbo->copy_to_owned(f.texture, f.width, f.height);
        if (owned) {
            frozen_cache[key] = FrozenEntry{owned, f.width, f.height};
            AVF_INFO(TAG, "[%s] prewarm: clip %d edge %s -> tex %u (%dx%d)",
                     name.c_str(), clip_index, first ? "first" : "last",
                     owned, f.width, f.height);
        }
    }

    // Build a FramePlan from the already-pulled per-track frames. ADR-0016.
    //
    // Index-aligned with `tracks`: frames[i] is the fetched frame for tracks[i].
    // The branchy "what contributes" policy (black/empty gate, gap/past-end
    // gate, zero-opacity gate, span time+scope matching, canvas size) lives in
    // the host-tested core (synthesise_render_plan). This method is the Android
    // Adapter around it: it builds the neutral inputs, runs the policy, logs
    // gate transitions for the preview-flicker diagnostic, then hydrates the
    // FramePlan by attaching the real GL textures (CachedFrame), Layouts, Clip
    // Effects and EffectInstances by the indices the core returned.
    //
    // No GL calls here either — the executor is the only place that dispatches
    // shaders.
    FramePlan synthesise_plan(ClockTime grid_t,
                              const std::vector<CachedFrame>& frames) {
        // --- neutral inputs for the core policy --------------------------------
        std::vector<SynthTrack> synth_tracks;
        synth_tracks.reserve(tracks.size());
        for (size_t i = 0; i < tracks.size(); ++i) {
            const auto& pt = tracks[i];
            const CachedFrame& src =
                (i < frames.size()) ? frames[i] : CachedFrame{};

            SynthTrack st;
            st.id = pt.id;
            st.sample_black = (src.black || src.texture == 0 ||
                               src.width <= 0 || src.height <= 0);
            st.clips.reserve(pt.clips.size());
            for (size_t j = 0; j < pt.clips.size(); ++j) {
                SynthClip sc;
                const TrackClip& tcj = pt.clips[j];
                sc.placed        = pt.placed[j];
                sc.is_still      = tcj.is_still();  // Freeze/Text: timeline-time curves (ADR-0036)
                sc.opacity       = tcj.opacity;
                sc.opacity_curve = tcj.opacity_curve;  // animated (ADR-0033)
                // Layout transform (ADR-0034): static scalars + animated curves;
                // synth resolves them at source-time into TrackPick.transform.
                sc.transform.scale        = tcj.scale;
                sc.transform.translate_x  = tcj.translate_x;
                sc.transform.translate_y  = tcj.translate_y;
                sc.transform.rotation_deg = tcj.rotation_deg;
                sc.scale_curve        = tcj.scale_curve;
                sc.translate_x_curve  = tcj.translate_x_curve;
                sc.translate_y_curve  = tcj.translate_y_curve;
                sc.rotation_curve     = tcj.rotation_curve;
                st.clips.push_back(std::move(sc));
            }
            synth_tracks.push_back(std::move(st));
        }

        std::vector<SynthSpan> synth_spans;
        synth_spans.reserve(effect_spans.size());
        for (const auto& s : effect_spans) {
            synth_spans.push_back(SynthSpan{s.start, s.end, s.target_track_id});
        }

        // Transitions (ADR-0029): resolve each authored track_id to its z-order
        // index, then hand the core neutral SynthTransitions. after_clip_index
        // is per-track (clips sorted by timeline_start), matching pt.clips.
        // `synth_transitions` is the FILTERED list handed to the core; the core
        // returns transition_index into THIS vector. `synth_src` is parallel and
        // holds the originating Transition so the hydration can resolve its name
        // + params by that index (the core stays identity-agnostic, ADR-0030).
        std::vector<SynthTransition>   synth_transitions;
        std::vector<const Transition*> synth_src;
        synth_transitions.reserve(transitions.size());
        synth_src.reserve(transitions.size());
        for (const auto& t : transitions) {
            const std::string tid = normalize_track_id(t.track_id);
            int ti = -1;
            for (size_t i = 0; i < tracks.size(); ++i) {
                if (tracks[i].id == tid) { ti = static_cast<int>(i); break; }
            }
            if (ti < 0) continue;
            SynthTransition st;
            st.track_index      = ti;
            st.after_clip_index = static_cast<int>(t.after_clip_index);
            st.duration         = t.duration;
            synth_transitions.push_back(st);
            synth_src.push_back(&t);
        }

        const RenderPlanPick pick = synthesise_render_plan(
            grid_t, synth_tracks, synth_spans, synth_transitions,
            proj_set_w_, proj_set_h_, frame_dur_ns_);

        // --- preview-flicker diagnostic: log only on gate transition -----------
        // Issue 2 (preview flicker) traces back to here when a track gets
        // dropped between two otherwise-stable frames.
        for (size_t i = 0; i < tracks.size() && i < pick.gates.size(); ++i) {
            PerTrack::PlanGate g;
            const char* why;
            switch (pick.gates[i]) {
                case PlanGate::kDroppedBlack:
                    g = PerTrack::PlanGate::kDroppedBlack;
                    why = "dropped: src black/empty"; break;
                case PlanGate::kDroppedNoClip:
                    g = PerTrack::PlanGate::kDroppedNoClip;
                    why = "dropped: no active clip"; break;
                case PlanGate::kDroppedZeroOpacity:
                    g = PerTrack::PlanGate::kDroppedZeroOpacity;
                    why = "dropped: opacity 0"; break;
                case PlanGate::kKept:
                default:
                    g = PerTrack::PlanGate::kKept; why = "kept"; break;
            }
            const auto& pt = tracks[i];
            if (pt.last_plan_gate != g) {
                AVF_INFO(TAG, "[%s] plan track[%zu/%s] %s @ t=%.3fs",
                         name.c_str(), i, pt.id.c_str(), why,
                         grid_t.is_valid() ? grid_t.nanoseconds() / 1e9 : -1.0);
                pt.last_plan_gate = g;
            }
        }

        // --- hydrate the FramePlan from the core's index picks -----------------
        FramePlan plan;
        plan.grid_t = grid_t;
        plan.out_w  = pick.out_w;
        plan.out_h  = pick.out_h;
        plan.tracks.reserve(pick.tracks.size());
        for (const auto& tp : pick.tracks) {
            auto& pt = tracks[tp.track_index];

            TrackRenderItem tr;
            tr.track_id = pt.id;

            auto make_item = [&](int clip_idx, const CachedFrame& src,
                                 float op, const ClipTransform& xf) {
                const TrackClip& c = pt.clips[clip_idx];
                ClipRenderItem item;
                item.source    = src;
                item.effects   = c.effects;
                item.layout    = DstRect{c.dst_x, c.dst_y, c.dst_w, c.dst_h};
                item.opacity   = op;
                item.transform = xf;  // resolved by synth (ADR-0034)
                return item;
            };

            const CachedFrame& live = frames[tp.track_index];  // kept ⇒ valid

            // Transition (ADR-0029): hydrate the live clip + the frozen
            // neighbour, ordered [outgoing, incoming] for the executor's
            // dissolve. If the frozen frame can't be decoded, fall through to
            // the plain single-clip path (a hard cut at the boundary).
            bool as_transition = false;
            if (tp.transition_index >= 0 &&
                tp.partner_clip_index >= 0) {
                CachedFrame frozen;
                const bool first =
                    (tp.partner_freeze == FreezeEdge::kFirstFrame);
                if (fetch_frozen_frame(tp.track_index, tp.partner_clip_index,
                                       first, frozen)) {
                    ClipRenderItem live_item =
                        make_item(tp.clip_index, live, tp.opacity, tp.transform);
                    ClipRenderItem frozen_item = make_item(
                        tp.partner_clip_index, frozen, tp.partner_opacity,
                        tp.partner_transform);
                    // first-frame frozen ⇒ partner is the INCOMING clip (live
                    // is outgoing); last-frame frozen ⇒ partner is OUTGOING.
                    if (first) {
                        tr.clips.push_back(std::move(live_item));    // outgoing
                        tr.clips.push_back(std::move(frozen_item));  // incoming
                    } else {
                        tr.clips.push_back(std::move(frozen_item));  // outgoing
                        tr.clips.push_back(std::move(live_item));    // incoming
                    }
                    tr.in_transition       = true;
                    tr.transition          =
                        synth_src[static_cast<std::size_t>(tp.transition_index)]
                            ->transition;
                    tr.transition_progress = tp.transition_progress;
                    as_transition = true;
                }
            }
            if (!as_transition) {
                tr.clips.push_back(
                    make_item(tp.clip_index, live, tp.opacity, tp.transform));
            }

            if (tp.track_fx_span >= 0) {
                const auto& es = effect_spans[tp.track_fx_span];
                tr.track_fx.push_back(
                    SpanEffect{es.effect, es.start});
            }
            plan.tracks.push_back(std::move(tr));
        }

        // Global Effect Segments STACK in span declaration order (ADR-0046):
        // every active global span contributes, chained by the executor.
        for (int idx : pick.global_fx_spans) {
            const auto& es = effect_spans[static_cast<std::size_t>(idx)];
            plan.global_fx.push_back(
                SpanEffect{es.effect, es.start});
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

    // Find a built-in Transition Definition by name; nullptr if unknown
    // (ADR-0030). The executor degrades an unknown name to a hard cut.
    const GLTransition* find_transition_def(const std::string& name) const noexcept {
        for (const auto& td : builtin_transitions()) {
            if (td.name == name) return &td;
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

    // Span-relative time (seconds, >= 0) an Effect Segment's time-driven pass
    // sees at grid_t: u_time = grid_t - span_start (ADR-0046). Derived from the
    // Composition Rate grid time so Preview and Export animate identically.
    static float span_u_time(ClockTime grid_t, ClockTime span_start) noexcept {
        if (!grid_t.is_valid()) return 0.0f;
        int64_t d = grid_t.nanoseconds() - span_start.nanoseconds();
        if (d < 0) d = 0;
        return static_cast<float>(static_cast<double>(d) / 1e9);
    }

    // Like run_effect_chain but for Effect Segments (track_fx): each pass gets
    // its own u_time from its span start (ADR-0046).
    bool run_span_effect_chain(CachedFrame& f,
                               const std::vector<SpanEffect>& chain,
                               ClockTime grid_t) {
        if (chain.empty()) return false;
        if (f.black || f.texture == 0 || f.width <= 0 || f.height <= 0) {
            return false;
        }
        bool applied = false;
        for (const auto& se : chain) {
            const GLEffect* e = find_effect_def(se.effect.name);
            if (!e) continue;
            const uint32_t out = fbo->apply_effect(
                f.texture, *e, se.effect, span_u_time(grid_t, se.span_start));
            if (!out) continue;
            f.texture = out;
            f.black   = false;
            applied   = true;
        }
        return applied;
    }

    // Draw one plan clip into the currently-bound FBO target: derive its model
    // matrix from the clip's Layout + transform (ADR-0034) and the source frame's
    // pixel size, against the canvas, then blit. This is the single place where
    // clip geometry meets the GL blit — every contributing-clip path (single
    // clip, both transition sides, degenerate-transition hard cut) routes through
    // here, so the canvas size comes straight from the FBO and callers never
    // re-thread the placement scalars.
    CompositorFbo::BlitResult draw_clip(const ClipRenderItem& item,
                                        const CachedFrame& f) {
        // ADR-0038 base_rect: when the frame carries a real sub-rect (text — the
        // decoration-free glyph box; anim — the static content box), aspect-fit
        // ONLY that base box into Layout and lay the full texture around it at the
        // same scale. Fitting the base (not the whole texture) is what keeps a
        // glyph rock-steady while its outline/shadow/glow grow the texture
        // non-uniformly OUTSIDE the box — the old expand+aspect_fit path re-fit
        // the *full* texture, whose changing aspect (plus integer aspect_fit
        // rounding) made the glyph jitter as you dragged a decoration slider.
        if (f.base_rect_w > 0.0f && f.base_rect_h > 0.0f) {
            return fbo->blit_2d_transformed(
                f.texture, item.opacity,
                text_base_model_matrix(item.layout.x, item.layout.y,
                                       item.layout.w, item.layout.h,
                                       f.base_rect_x, f.base_rect_y,
                                       f.base_rect_w, f.base_rect_h,
                                       f.width, f.height,
                                       fbo->output_width(), fbo->output_height(),
                                       item.transform));
        }
        // No base sub-rect (decoded video / full-texture static text): plain
        // aspect-fit of the whole texture into Layout.
        return fbo->blit_2d_transformed(
            f.texture, item.opacity,
            clip_model_matrix(item.layout.x, item.layout.y,
                              item.layout.w, item.layout.h,
                              f.width, f.height,
                              fbo->output_width(), fbo->output_height(),
                              item.transform));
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

        // Lazy-init / rebuild the FBO at the Project Resolution (ADR-0016).
        if (!ensure_fbo()) return false;
        if (!fbo->make_current()) return false;
        // Reap textures freed by decode-source leases dropped on other threads
        // (this context shares their group). Runs every composite, so orphans
        // from a torn-down clip's GlFrameCache are freed within a frame even
        // when no source is actively capturing (idle hold-last / post-edit).
        gl_reaper_drain(egl_share);
        const uint32_t held_tex = held_texture_query ? held_texture_query() : 0;
        fbo->begin(held_tex);

        bool any_drawn = false;
        for (const auto& tr : plan.tracks) {
            if (tr.clips.empty()) continue;

            // Transition (ADR-0029/0030): two clips ([outgoing, incoming]),
            // each rendered to its own canvas texture (effects + aspect-fit
            // baked in), then combined through the named Transition Definition's
            // two-sampler shader into the dedicated transition target, composited
            // as one opaque picture (clip opacities fold into the sides).
            if (tr.in_transition && tr.clips.size() == 2) {
                CachedFrame fa = tr.clips[0].source;  // outgoing
                CachedFrame fb = tr.clips[1].source;  // incoming
                if (fa.texture == 0 && fb.texture == 0) continue;

                float p = tr.transition_progress;
                if (p < 0.0f) p = 0.0f;
                if (p > 1.0f) p = 1.0f;

                const GLTransition* def = find_transition_def(tr.transition.name);

                // Degenerate: only one side decoded, or an unknown Definition
                // name — draw the side that should be LIVE at p (lead-in shows
                // the outgoing, lag the incoming) as a hard cut, never a stall.
                if (fa.texture == 0 || fb.texture == 0 || !def) {
                    const bool use_a = (fb.texture == 0) ||
                                       (fa.texture != 0 && p < 0.5f);
                    const ClipRenderItem& only = use_a ? tr.clips[0] : tr.clips[1];
                    CachedFrame& f = use_a ? fa : fb;
                    if (f.texture == 0) continue;
                    run_effect_chain(f, only.effects);
                    fbo->bind_for_blend();
                    draw_clip(only, f);
                    any_drawn = true;
                    continue;
                }

                // Render outgoing → from-texture, incoming → to-texture. Each
                // side has its OWN target, so the two effect chains never alias
                // the effect_tex_ ping-pong.
                if (fbo->begin_transition_side(/*to=*/false)) {
                    run_effect_chain(fa, tr.clips[0].effects);
                    fbo->resume_transition_side(/*to=*/false);
                    draw_clip(tr.clips[0], fa);

                    fbo->begin_transition_side(/*to=*/true);
                    run_effect_chain(fb, tr.clips[1].effects);
                    fbo->resume_transition_side(/*to=*/true);
                    draw_clip(tr.clips[1], fb);

                    const uint32_t mixed =
                        fbo->run_transition(*def, p, tr.transition.params);
                    if (mixed != 0) {
                        CachedFrame mf;
                        mf.texture = mixed;
                        mf.width   = fbo->output_width();
                        mf.height  = fbo->output_height();
                        mf.black   = false;
                        // track_fx (ADR-0010) on the unified, combined output.
                        run_span_effect_chain(mf, tr.track_fx, plan.grid_t);
                        fbo->bind_for_blend();
                        fbo->blit_2d(mf.texture, 1.0f);
                        any_drawn = true;
                    }
                }
                continue;
            }

            // Single contributing clip — the common case.
            const ClipRenderItem& item = tr.clips.front();
            CachedFrame f = item.source;

            bool bounced = run_effect_chain(f, item.effects);
            if (run_span_effect_chain(f, tr.track_fx, plan.grid_t)) bounced = true;
            if (bounced) fbo->bind_for_blend();

            const auto br = draw_clip(item, f);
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
                         f.texture, f.width, f.height, item.opacity,
                         item.layout.x, item.layout.y, item.layout.w,
                         item.layout.h, why);
            }
            any_drawn = true;
        }
        if (!any_drawn) { fbo->end(); return false; }

        // Global Effect Track spans run on the composited frame, after all
        // tracks have been blended. apply_effect writes into the effect
        // ping-pong target (effect_tex_), NOT the ring output slot. If we
        // handed that ping-pong straight to the sink (as this used to), we'd
        // reopen the cross-thread black flash for effected previews: the sink
        // samples effect_tex_ while the NEXT composite's apply_effect clears it
        // to black and overwrites it — the exact race the out_tex_ ring +
        // begin() handshake was built to close, but effect_tex_ is outside that
        // protection. So resolve the final effect result BACK into the ring
        // slot before end(): the texture published to the sink is ALWAYS a ring
        // slot (handshake-protected), and the end() glFinish still barriers the
        // last write. (bind_for_blend + blit_2d mirrors how the transition
        // mixed result is folded into the ring above.)
        uint32_t fx_out = fbo->output_texture();
        for (const auto& se : plan.global_fx) {
            const GLEffect* e = find_effect_def(se.effect.name);
            if (!e) continue;
            const uint32_t res = fbo->apply_effect(
                fx_out, *e, se.effect, span_u_time(plan.grid_t, se.span_start));
            if (res) fx_out = res;
        }
        if (fx_out != fbo->output_texture()) {
            fbo->bind_for_blend();
            fbo->blit_2d(fx_out, 1.0f);
        }
        fbo->end();

        out.texture = fbo->output_texture();
        out.width   = fbo->output_width();
        out.height  = fbo->output_height();
        out.pts     = plan.grid_t;        // ADR-0016: grid time is authoritative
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

void Compositor::set_project_resolution(int width, int height) noexcept {
    impl_->proj_set_w_ = width;
    impl_->proj_set_h_ = height;
}

void Compositor::set_frame_duration(ClockTime frame_dur) noexcept {
    impl_->frame_dur_ns_ =
        frame_dur.is_valid() && frame_dur.nanoseconds() > 0 ? frame_dur.nanoseconds() : 0;
}

bool Compositor::set_clip_transform(const std::string& id, float scale,
                                    float translate_x, float translate_y,
                                    float rotation_deg) noexcept {
    bool found = false;
    for (auto& pt : impl_->tracks) {
        for (auto& c : pt.clips) {
            if (c.id != id) continue;
            c.scale        = scale;
            c.translate_x  = translate_x;
            c.translate_y  = translate_y;
            c.rotation_deg = rotation_deg;
            // Phase 1 transform is STATIC: drop any curve so the scalars win
            // (eval_channel uses the curve iff non-empty). Keyframe animation
            // is a separate future feature and never co-exists here.
            c.scale_curve       = PropertyCurve{};
            c.translate_x_curve = PropertyCurve{};
            c.translate_y_curve = PropertyCurve{};
            c.rotation_curve    = PropertyCurve{};
            found = true;
        }
    }
    return found;
}

bool Compositor::set_clip_text_style(const std::string& id, const TextSpec& style,
                                     float dst_x, float dst_y,
                                     float dst_w, float dst_h) noexcept {
    bool found = false;
    for (auto& pt : impl_->tracks) {
        for (auto& c : pt.clips) {
            if (c.id != id) continue;
            if (c.text.content.empty()) continue;  // only Text Clips carry style
            // Overwrite STYLE only; keep content / size / font so the Text Pass
            // re-rasterises the same string with the new look (cache miss on the
            // content+style key). Shared with the host path so the field set can't
            // drift (avf::apply_text_style_fields).
            apply_text_style_fields(c.text, style);
            // dst rescaled by the host so the 字号 holds when a band inset grew the
            // texture (read per-composite at make_item, like the transform scalars).
            c.dst_x = dst_x;
            c.dst_y = dst_y;
            c.dst_w = dst_w;
            c.dst_h = dst_h;
            found = true;
        }
    }
    return found;
}

void Compositor::set_effect_spans(std::vector<EffectSpan> spans) {
    impl_->effect_spans = std::move(spans);
}

bool Compositor::set_effect_span_param(const std::string& id,
                                       const std::string& key,
                                       const ParamValue& value) noexcept {
    if (id.empty()) return false;
    bool found = false;
    for (auto& s : impl_->effect_spans) {
        if (s.id != id) continue;
        s.effect.params[key] = value;   // read by the next synthesise_plan
        found = true;
    }
    return found;
}

void Compositor::set_transitions(std::vector<Transition> transitions) {
    impl_->transitions = std::move(transitions);
}

bool Compositor::set_transition_duration(const std::string& track_id,
                                         std::size_t after_clip_index,
                                         ClockTime duration) noexcept {
    // Runs on the timeline worker (same thread as synthesise_plan, which reads
    // impl_->transitions per composite) — no lock needed. Only the window width
    // changes; the resolved track index + frozen boundary frames are unaffected.
    const std::string tid = normalize_track_id(track_id);
    for (auto& t : impl_->transitions) {
        if (normalize_track_id(t.track_id) == tid &&
            t.after_clip_index == after_clip_index) {
            t.duration = duration;
            return true;
        }
    }
    return false;
}

void Compositor::prewarm_transitions() {
    impl_->prewarm_transitions();
}

void Compositor::set_shared_egl_context(void* display, void* share_context,
                                        void* config) noexcept {
    impl_->egl_display = display;
    impl_->egl_share   = share_context;
    impl_->egl_config  = config;
}

void Compositor::set_default_font_bytes(std::vector<unsigned char> bytes) {
    impl_->font_bytes_ = std::move(bytes);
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
        // build_track stashes clips + PlacedClipMaps (still clips get a freeze
        // map, ADR-0032/0036) and opens the VideoTrack on the shared context.
        if (auto rc = impl_->build_track(pt, id, buckets[id], i); !rc) {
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
    // Pre-warm the Text Pass before returning so the cold open (already behind
    // the rebuild spinner) absorbs the font-parse + shader-compile cost instead
    // of the user's first keystroke (ADR-0036).
    impl_->prewarm_text();
    return ok();
}

void Compositor::close() {
    // Stop the Filmstrip renderers first (own thread + EGL window surface each),
    // before the shared context / tracks it samples from are torn down.
    for (auto& r : impl_->filmstrip_renderer) r.stop();
    for (auto& t : impl_->tracks) {
        if (t.pump)  t.pump->stop();   // joins the decode thread, closes the VideoTrack
        if (t.track) t.track->close();
    }
    impl_->tracks.clear();
    if (impl_->fbo) {
        // Text/Image Pass GL objects share the FBO's context — free them while
        // it is still current, before the FBO context is torn down (ADR-0036).
        if (impl_->fbo->make_current()) {
            if (impl_->text_pass_)  impl_->text_pass_->teardown();
            if (impl_->image_pass_) impl_->image_pass_->teardown();
        }
        impl_->text_pass_.reset();
        impl_->image_pass_.reset();
        impl_->fbo->teardown();
        impl_->fbo.reset();
    } else {
        impl_->text_pass_.reset();
        impl_->image_pass_.reset();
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
    impl_->inject_text_frames(timeline_time, frames);  // ADR-0036
    impl_->inject_image_frames(timeline_time, frames);  // Image Clip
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
    impl_->inject_text_frames(tl, frames);  // ADR-0036
    impl_->inject_image_frames(tl, frames);  // Image Clip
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
                    // plan once no clip covers grid_t (the kDroppedNoClip gate,
                    // i.e. once grid_t actually moves past the track's last clip
                    // end), which is the right boundary; clearing have_held here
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
    impl_->inject_text_frames(grid_t, frames);  // ADR-0036
    impl_->inject_image_frames(grid_t, frames);  // Image Clip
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

    // Snapshot Transition boundary frames now, on the worker thread, while the
    // VideoTracks are still owned here and BEFORE the first sampled frame — so
    // the realtime sample_composite path never decodes (ADR-0029). One-time.
    impl_->prewarm_transitions();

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
        pt.pump->set_filmstrip_fill_active(impl_->film_fill_active);
        pt.pump->set_filmstrip_view(ClockTime{impl_->film_view_lo_ns},
                                    ClockTime{impl_->film_view_hi_ns},
                                    impl_->film_rung_ns);
    }
    // Bring up the Filmstrip renderer now that EGL handles are known; (re)apply
    // any window the host set before start_pumps (ADR-0044).
    impl_->ensure_filmstrip_renderer();
    for (int k = 0; k < Impl::kFilmBuffers; ++k) {
        if (impl_->filmstrip_window[k])
            impl_->filmstrip_renderer[k].set_surface(impl_->filmstrip_window[k]);
    }
    AVF_INFO(TAG, "[%s] pumps started: %zu", impl_->name.c_str(),
             impl_->tracks.size());
    return ok();
}

bool Compositor::pumps_active() const noexcept {
    return !impl_->tracks.empty() && impl_->tracks.front().pump != nullptr;
}

Result<void> Compositor::reconcile(std::vector<TrackClip> clips,
                                   std::vector<std::string> z_order,
                                   ClockTime landing) {
    if (!pumps_active()) {
        return fail(ErrorCode::NotSupported, "Compositor::reconcile: pumps not active");
    }
    if (clips.empty()) {
        return fail(ErrorCode::NotSupported, "Compositor::reconcile: empty timeline");
    }

    auto norm = [](const std::string& id) { return normalize_track_id(id); };

    // Bucket the desired clips by normalized track id, sorted by timeline_start
    // (so the per-track order matches open()/VideoTrack and the Compositor stash).
    std::unordered_map<std::string, std::vector<TrackClip>> buckets;
    std::vector<std::string> desired_ids;
    for (const auto& c : clips) {
        const std::string id = norm(c.track_id);
        if (!buckets.count(id)) desired_ids.push_back(id);
        buckets[id].push_back(c);
    }
    for (auto& kv : buckets) {
        std::sort(kv.second.begin(), kv.second.end(),
                  [](const TrackClip& a, const TrackClip& b) {
                      return a.timeline_start < b.timeline_start;
                  });
    }

    // ADR-0041: the track SET may now differ by ADDED tracks (a new lane — all
    // additive, opens only) and/or REMOVED tracks (a lane moved/deleted empty —
    // absent from `buckets`, all closes). A KEPT track still follows ADR-0002's
    // per-track shape (additive OR reparam/delete). A track that BOTH opens and
    // closes a source still degrades to the warm rebuild.

    // Pass 1 — VALIDATE before touching anything, so an ineligible edit leaves
    // the live preview intact and the caller can rebuild from a clean state.
    // Only KEPT tracks need the shape check; an added track is trivially
    // additive and a removed track is trivially all-closes.
    for (const auto& pt : impl_->tracks) {
        auto it = buckets.find(pt.id);
        if (it == buckets.end()) continue;  // removed track — dropped in Pass 2
        const auto& desired = it->second;
        std::vector<ReconcileClipId> cur, want;
        cur.reserve(pt.clips.size());
        for (const auto& c : pt.clips) cur.push_back({c.id, c.source_uri, false});
        want.reserve(desired.size());
        for (const auto& c : desired) want.push_back({c.id, c.source_uri, false});
        const ReconcilePlan plan = compute_reconcile_plan(cur, want);
        // Additive (keep all, open new) OR delete/reparam (open none, may close).
        // An edit that both opens and closes (source-replace / delete+add) is out.
        if (!reconcile_lane_reconciles_in_place(plan, cur.size())) {
            return fail(ErrorCode::NotSupported,
                        "Compositor::reconcile: track '" + pt.id +
                            "' both opens and closes a source");
        }
    }

    // Pass 2 — APPLY. (a) Re-parameterise kept tracks in place (decoders kept).
    // (b) Drop tracks that vanished from the desired set (moved/deleted empty).
    // (c) Build + start a pump for each newly added track (a text lane opens no
    // decoder, so this is ~free; a media lane opens only its own source).
    std::vector<size_t> drop_idx;
    for (size_t i = 0; i < impl_->tracks.size(); ++i) {
        auto&      pt = impl_->tracks[i];
        const auto it = buckets.find(pt.id);
        if (it == buckets.end()) {     // (b) removed track
            drop_idx.push_back(i);
            continue;
        }
        auto desired = it->second;     // copy: the pump consumes one, stash keeps one
        if (auto rc = pt.pump->reconcile(desired, landing); !rc) {
            AVF_ERROR(TAG,
                      "[%s] reconcile: pump '%s' failed (%s) — caller must rebuild",
                      impl_->name.c_str(), pt.id.c_str(),
                      rc.error().message().c_str());
            return rc;   // a partial apply: the caller tears down + rebuilds clean
        }
        pt.clips = std::move(desired);
        pt.placed.clear();
        pt.placed.reserve(pt.clips.size());
        for (const auto& c : pt.clips) {
            if (c.still_duration.is_valid() && c.still_duration.nanoseconds() > 0) {
                const ClockTime still = c.timeline_duration.is_valid()
                                        ? c.timeline_duration
                                        : c.still_duration;
                pt.placed.emplace_back(PlacedClipMap::freeze(
                    c.source_in, still, c.timeline_start));
            } else {
                pt.placed.emplace_back(c.source_in, c.source_out, c.speed,
                                       c.timeline_start, c.timeline_duration);
            }
        }
        pt.has_last = false;   // hold-last frame was stamped through the old trim
        pt.synced   = false;
    }
    // (b) Drop removed tracks back-to-front (stop joins the decode thread).
    for (auto rit = drop_idx.rbegin(); rit != drop_idx.rend(); ++rit) {
        auto& pt = impl_->tracks[*rit];
        if (pt.pump)  pt.pump->stop();
        if (pt.track) pt.track->close();
        impl_->tracks.erase(impl_->tracks.begin() + static_cast<long>(*rit));
    }
    // (c) Add new tracks in desired (z) order, building + starting each pump.
    size_t added = 0;
    for (const auto& id : desired_ids) {
        const bool exists = std::any_of(
            impl_->tracks.begin(), impl_->tracks.end(),
            [&](const Impl::PerTrack& pt) { return pt.id == id; });
        if (exists) continue;
        Impl::PerTrack pt;
        const size_t index = impl_->tracks.size();
        if (auto rc = impl_->build_track(pt, id, buckets[id], index); !rc) {
            AVF_ERROR(TAG, "[%s] reconcile: add track '%s' open failed (%s) — "
                           "caller must rebuild", impl_->name.c_str(), id.c_str(),
                      rc.error().message().c_str());
            return rc;
        }
        if (auto rc = impl_->start_pump_for(pt, index); !rc) {
            AVF_ERROR(TAG, "[%s] reconcile: add track '%s' pump start failed (%s)",
                      impl_->name.c_str(), id.c_str(), rc.error().message().c_str());
            return rc;
        }
        impl_->tracks.push_back(std::move(pt));
        ++added;
    }
    impl_->track_order = std::move(z_order);
    AVF_INFO(TAG, "[%s] reconcile: in-place %zu track(s) (+%zu added, -%zu removed)",
             impl_->name.c_str(), impl_->tracks.size(), added, drop_idx.size());
    return ok();
}

void Compositor::set_held_texture_query(std::function<uint32_t()> q) {
    impl_->held_texture_query = std::move(q);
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
    AVF_INFO(TAG, "play(): scrub_fill_active=false (filmstrip fill stays on)");
    // B-strict (ADR-0015): playing closes every SCRUB fill source so playback
    // uses zero scrub codecs. Filmstrip fill is independent and keeps running.
    // Done before pump->play() so the scrub fill thread has a chance to flush
    // before the preview decoders compete for the codec budget.
    impl_->is_playing         = true;
    impl_->scrub_fill_active  = false;
    impl_->scrub_fills_yielded = false;
    for (auto& t : impl_->tracks) {
        if (t.pump) {
            t.pump->set_scrub_fill_active(false);
            t.pump->set_filmstrip_fill_active(impl_->film_fill_active);
            t.pump->set_coarse_fill_paused(false);
        }
    }
    for (auto& t : impl_->tracks) if (t.pump) t.pump->play();
}

void Compositor::prewarm(ClockTime t) {
    // Yield hardware codecs: pause all fill threads so prewarm gets near-exclusive
    // decoder access. Fill threads break out at their next preemption check (one
    // get_frame_at, ~50-100ms worst case) and close their codec sources.
    for (auto& pt : impl_->tracks) {
        if (pt.pump) {
            pt.pump->set_scrub_fill_active(false);
            pt.pump->set_filmstrip_fill_active(false);
            pt.pump->set_coarse_fill_paused(true);
        }
    }
    for (auto& pt : impl_->tracks) {
        if (pt.pump) pt.pump->prewarm(t);
    }
    // Restore filmstrip and coarse (ADR-0015: filmstrip stays on during playback).
    // Scrub fill stays off - play() confirms this.
    for (auto& pt : impl_->tracks) {
        if (pt.pump) {
            pt.pump->set_filmstrip_fill_active(true);
            pt.pump->set_coarse_fill_paused(false);
        }
    }
}

void Compositor::pause() {
    AVF_INFO(TAG,
             "pause(): snap scrub_center=%.3fs (playhead) -> scrub_fill_active=true",
             impl_->playhead_tl_ns / 1e9);
    impl_->is_playing         = false;
    impl_->scrub_fills_yielded = false;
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
        if (t.pump) {
            t.pump->set_scrub_fill_active(true);
            t.pump->set_filmstrip_fill_active(impl_->film_fill_active);
            t.pump->set_coarse_fill_paused(false);
        }
    }
}

void Compositor::restore_fills_after_scrub() noexcept {
    if (!impl_->scrub_fills_yielded) return;
    impl_->scrub_fills_yielded = false;
    const ClockTime center{impl_->playhead_tl_ns};
    impl_->scrub_center_tl_ns = impl_->playhead_tl_ns;
    for (auto& pt : impl_->tracks) {
        if (!pt.pump) continue;
        pt.pump->set_scrub_center(center);
        pt.pump->set_scrub_fill_active(impl_->scrub_fill_active);
        pt.pump->set_filmstrip_fill_active(impl_->film_fill_active);
        pt.pump->set_coarse_fill_paused(false);
    }
}

void Compositor::seek(ClockTime t, bool interactive) {
    const int64_t tn = t.is_valid() ? t.nanoseconds() : 0;
    AVF_INFO(TAG, "seek(): %.3fs (interactive=%d)", tn / 1e9, interactive ? 1 : 0);
    if (impl_->scrub_last_seek_ns != INT64_MIN && tn != impl_->scrub_last_seek_ns) {
        impl_->scrub_prefer_after = tn < impl_->scrub_last_seek_ns;
    }
    impl_->scrub_last_seek_ns = tn;
    // Move the Scrub Window center alongside the playhead (ADR-0015): the
    // fill priority and eviction direction follow the user's gesture.
    impl_->scrub_center_tl_ns = tn;
    // The playhead moves to the sought time too — keep the tracked value fresh so
    // the Filmstrip render window (centred on the live playhead) follows the
    // finger during an interactive scrub, not just during playback.
    impl_->playhead_tl_ns = tn;
    if (interactive) {
        if (!impl_->scrub_fills_yielded) {
            impl_->scrub_fills_yielded = true;
            for (auto& pt : impl_->tracks) {
                if (!pt.pump) continue;
                pt.pump->set_scrub_fill_active(false);
                pt.pump->set_filmstrip_fill_active(false);
                pt.pump->set_coarse_fill_paused(true);
            }
        }
    } else {
        impl_->scrub_fills_yielded = false;
    }
    for (auto& pt : impl_->tracks) {
        if (!pt.pump) continue;
        pt.pump->set_playhead(t);
        pt.pump->seek(t, interactive);
        if (!interactive) {
            pt.pump->set_scrub_center(t);
            pt.pump->set_scrub_fill_active(impl_->scrub_fill_active);
            pt.pump->set_filmstrip_fill_active(impl_->film_fill_active);
            pt.pump->set_coarse_fill_paused(false);
        }
        // Committed seek: invalidate hold-last so a stale frame from before the
        // seek can't show (the worker waits for the exact frame before
        // presenting, so this never flashes black). Interactive scrub: KEEP
        // hold-last — a backward drag routinely outruns the decode/scrub cache,
        // and holding the previous frame for that tick reads as smooth, whereas
        // dropping to black (no proxy + no hold-last yet) is the user-visible
        // "scrub back → black → image" flash.
        if (!interactive) pt.has_last = false;
    }
    // Do NOT re-tile the filmstrip per seek tick. The strip's on-screen scroll is
    // a HOST Compose translation keyed on the live playhead (AVF-Demo ADR-0007), so
    // it tracks the finger 1:1 in the SAME window frame as the ruler — no drift. The
    // engine only re-tiles on a low-frequency re-anchor (set_filmstrip_anchor, when
    // the playhead nears the edge of the pre-rendered span) or a view/fill change.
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

void Compositor::set_filmstrip_fill_active(bool active) noexcept {
    impl_->film_fill_active = active;
    for (auto& t : impl_->tracks) {
        if (t.pump) t.pump->set_filmstrip_fill_active(active);
    }
}

namespace {
// ADR-0044 Thumbnail Ladder: pick the coarsest rung (fewest thumbnails) whose
// source-time interval still avoids visible per-cell repeats at this zoom, i.e.
// interval ≤ seconds-per-cell (cell ≈ 64px). Rungs are fixed so stretching only
// selects a rung; cached thumbnails are reused and only new gaps are filled.
// (A candidate to migrate into a host-testable core/filmstrip_policy later.)
int64_t filmstrip_rung_ns(double px_per_sec) noexcept {
    if (px_per_sec <= 0.0) return 1'000'000'000LL;
    // Wider cells → fewer thumbnails (剪映-like): each covers more time, so a
    // portrait clip no longer spawns a dense ribbon of narrow frames (fewer
    // decodes, faster coverage, less GPU). ~120px reads as roughly square on the
    // ~150px-tall video band and centre-crops the frame to fill.
    constexpr double kCellPx      = 120.0;
    const double     sec_per_cell = kCellPx / px_per_sec;
    static const int64_t kRungsNs[] = {4'000'000'000LL, 2'000'000'000LL,
                                       1'000'000'000LL, 500'000'000LL,
                                       250'000'000LL};
    for (int64_t r : kRungsNs) {
        if (static_cast<double>(r) <= sec_per_cell * 1e9) return r;
    }
    return kRungsNs[sizeof(kRungsNs) / sizeof(kRungsNs[0]) - 1];  // finest
}
}  // namespace

void Compositor::set_filmstrip_view(ClockTime visible_lo, ClockTime visible_hi,
                                    double px_per_sec) noexcept {
    const int64_t lo  = visible_lo.is_valid() ? visible_lo.nanoseconds() : 0;
    const int64_t hi  = visible_hi.is_valid() ? visible_hi.nanoseconds() : 0;
    const int64_t rung = filmstrip_rung_ns(px_per_sec);
    {
        std::lock_guard<std::mutex> lk(impl_->film_view_mu_);
        impl_->film_view_lo_ns  = lo;
        impl_->film_view_hi_ns  = hi;
        impl_->film_px_per_sec  = px_per_sec;
        impl_->film_rung_ns     = rung;
    }
    for (auto& t : impl_->tracks) {
        if (t.pump) t.pump->set_filmstrip_view(ClockTime{lo}, ClockTime{hi}, rung);
    }
    // Drive BOTH Filmstrip renderers (ADR-0044): a valid range enables the
    // low-cadence redraw (so thumbnails appear as the sweep fills them) and a
    // repaint now; an empty range parks them.
    const bool have_view = hi > lo;
    for (auto& r : impl_->filmstrip_renderer) {
        r.set_continuous(have_view);
        if (have_view) r.invalidate();
    }
}

void Compositor::set_filmstrip_trim(const std::string& clip_id, bool active,
                                    ClockTime timeline_start, ClockTime source_in,
                                    ClockTime source_out, ClockTime still_duration,
                                    double speed) noexcept {
    // Broadcast the live trim PREVIEW (剪映 跟手) to every track; only the pump
    // owning clip_id acts. Then re-tile all Filmstrip renderers so the band
    // follows the handle immediately — filmstrip_sample already reflects the
    // override; the sweep refines any newly-exposed source in the background.
    for (auto& t : impl_->tracks) {
        if (t.pump)
            t.pump->set_filmstrip_trim(clip_id, active, timeline_start, source_in,
                                       source_out, still_duration, speed);
    }
    for (auto& r : impl_->filmstrip_renderer) r.invalidate();
}

void Compositor::set_filmstrip_surface(int k, void* window) noexcept {
    if (k < 0 || k >= Impl::kFilmBuffers) return;
    impl_->filmstrip_window[k] = window;
    // Start the renderers if EGL is ready (host may set the surface before
    // start_pumps; start_pumps re-applies the stashed window too). Attach/detach
    // is idempotent and thread-safe inside the renderer.
    impl_->ensure_filmstrip_renderer();
    impl_->filmstrip_renderer[k].set_surface(window);
}

void Compositor::set_filmstrip_present_callback(
    std::function<void(int64_t)> cb) noexcept {
    std::lock_guard<std::mutex> lk(impl_->film_view_mu_);
    impl_->filmstrip_present_cb = std::move(cb);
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
    // Deliberately do NOT move the Filmstrip anchor or re-tile here. The strip's
    // on-screen scroll is driven by the HOST (a Compose translation keyed on the
    // live playhead, AVF-Demo ADR-0007), so the thumbnails and the ruler share ONE
    // position source and one frame and cannot drift/jitter. The engine only
    // re-tiles on a re-anchor (set_filmstrip_anchor) or a view/fill change
    // (set_filmstrip_view) — both low-frequency. Moving film_center_ns per tick
    // here is exactly what made the strip jitter against the ruler during playback.
}

void Compositor::set_filmstrip_anchor(int k, int64_t timeline_ns) noexcept {
    if (k < 0 || k >= Impl::kFilmBuffers) return;
    AVF_INFO(TAG, "[%s] filmstrip anchor[%d] <- %lldms", impl_->name.c_str(), k,
             static_cast<long long>(timeline_ns / 1'000'000));
    {
        std::lock_guard<std::mutex> lk(impl_->film_view_mu_);
        impl_->film_center_ns[k] = timeline_ns;
    }
    impl_->invalidate_filmstrip(k);
}

void Compositor::set_filmstrip_overlay_layout(
    const std::vector<Compositor::OverlayLane>& lanes) noexcept {
    {
        std::lock_guard<std::mutex> lk(impl_->film_view_mu_);
        impl_->film_overlay_lanes_.clear();
        impl_->film_overlay_lanes_.reserve(lanes.size());
        for (const auto& ln : lanes)
            impl_->film_overlay_lanes_.push_back({ln.track_id, ln.y, ln.h});
    }
    // Re-tile both Overlay buffers so the new lane rows show immediately (a
    // vertical scroll / lane add-remove is a re-anchor-class event, low freq).
    impl_->invalidate_filmstrip(2);
    impl_->invalidate_filmstrip(3);
}

Result<void> Compositor::sample_composite(ClockTime t, CachedFrame& out,
                                          bool& all_eos, bool allow_proxy) {
    if (!pumps_active()) {
        return fail(ErrorCode::InvalidState, "Compositor: pumps not started");
    }
    all_eos = true;
    std::vector<CachedFrame> frames(impl_->tracks.size());
    // P1 of ADR-0013: per-track, prefer the pump's decoded ring frame when it
    // is within tolerance of t (exact, full-res); else fall back to the nearest
    // Proxy Frame from the track's Scrub Cache (non-blocking, read-only); else
    // hold the previous exact frame if available; else black. Proxy WINS over
    // hold-last (preview_fallback / ADR-0013 amendment, commit 7001ac9): a stale
    // held frame at a moved playhead reads as a freeze, whereas the proxy tracks
    // the scrub position — see core::preview_fallback for the ordered policy. A
    // frame within the tick's composition window IS the exact frame, not replaced.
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
    constexpr int64_t kPlayingExactToleranceNs = 200'000'000LL;
    const int64_t scrub_tol_ns =
        impl_->frame_dur_ns_ > 0 ? impl_->frame_dur_ns_ : 33'333'333LL;
    const int64_t exact_tol_ns =
        impl_->is_playing ? kPlayingExactToleranceNs : scrub_tol_ns;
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
        const bool use_bracketed = impl_->is_playing && bracketed;
        const bool exact_close = preview_is_exact(got, use_bracketed,
                                                  pt.pump->reached_eos(), diff,
                                                  exact_tol_ns);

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
            const int64_t proxy_pts_ns =
                (have_proxy && proxy.pts.is_valid()) ? proxy.pts.nanoseconds()
                                                    : INT64_MIN;
            const int64_t last_pts_ns =
                (pt.has_last && pt.last_frame.pts.is_valid())
                    ? pt.last_frame.pts.nanoseconds()
                    : INT64_MIN;
            const int64_t proxy_dist = preview_pts_distance(tn, proxy_pts_ns);
            const int64_t last_dist  = preview_pts_distance(tn, last_pts_ns);
            const PreviewFallback fb =
                impl_->is_playing
                    ? preview_fallback(have_proxy, pt.has_last, got)
                    : preview_fallback_closer(have_proxy, proxy_dist,
                                              pt.has_last, last_dist,
                                              got, diff);
            switch (fb) {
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
    impl_->inject_text_frames(t, frames);  // ADR-0036
    impl_->inject_image_frames(t, frames);  // Image Clip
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
        // A pump caches its duration asynchronously on its worker thread at
        // startup (set after the track opens); during that window
        // pump->duration() is None. Fall back to the track's synchronous,
        // clip-derived duration so a duration() query issued right after a
        // (re)build — notably the reconcile landing clamp — sees the real
        // timeline length instead of momentarily dropping a still-priming
        // track (which would clamp the playhead onto a shorter track's end,
        // e.g. a text overlay).
        ClockTime td = t.pump ? t.pump->duration() : kClockTimeNone;
        if (!td.is_valid() && t.track) td = t.track->duration();
        if (td.is_valid() && td > d) { d = td; any = true; }
    }
    return any ? d : kClockTimeNone;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
