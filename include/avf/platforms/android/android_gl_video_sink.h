// AndroidGLVideoSink — terminal video consumer that runs the decoded frame
// through a small EGL/GLES3 effects pipeline before presenting on the
// app-provided display surface.
//
// Pipeline data path:
//     AndroidVideoDecoder           q-v-render           AndroidGLVideoSink
//       └─ output to ──┐                                 ┌─ MediaCodec slot ─┐
//                      │  decoder_surface_window()       │ release(true) on  │
//                      │  (ANativeWindow wrapping our    │ render thread:    │
//                      │  internal SurfaceTexture)       │ frame lands in    │
//                      │                                 │ SurfaceTexture's  │
//                      └──> [SurfaceTexture queue] ─────►│ BufferQueue ─────►│
//                                                        │ updateTexImage    │
//                                                        │ -> OES texture    │
//                                                        │ -> effects FBO    │
//                                                        │ -> eglSwapBuffers │
//                                                        │ to display window │
//                                                        └───────────────────┘
//
// API surface:
//   - set_display_surface(ANativeWindow*) — app display window for EGL.
//   - set_effects({"grayscale","invert"}) — ordered list of built-in
//     fragment-shader passes. Unknown names cause READY transition to fail.
//   - decoder_surface_window() — only valid AFTER READY. Editor must call
//     this and feed the result into AndroidVideoDecoder::set_output_surface
//     so the codec writes directly into our SurfaceTexture.
//
// Threading:
//   chain_fn runs on q-v-render's task thread. It computes wall_target
//   from the audio-master clock + PLL, blocks until wall_target
//   (interruptible by FlushStart via flush_cv_), then hands the frame
//   to a depth-1 queue. Blocking the chain task is what creates upstream
//   back-pressure: q-v-render fills → vdec.finish_frame blocks →
//   MediaCodec stalls at wall-rate, so the decoder can't run ahead.
//   A dedicated render thread owns the EGL context; it pops (meta,
//   target_ns), calls meta.release_now(true), runs updateTexImage +
//   getTimestamp verification + effects + swap. The render thread no
//   longer paces — it draws as fast as it can dequeue, and the chain
//   task gates the dequeue rate.
//
// API baseline:
//   - This element uses NDK ASurfaceTexture_*, which requires Android API
//     28 (Pie). The host app must build with ANDROID_PLATFORM=android-28+
//     to link the symbols. The Editor facade gates on availability.
//   - Construction still touches Java once via JNI to instantiate the
//     android.graphics.SurfaceTexture and android.view.Surface backing the
//     ASurfaceTexture handle (there is no native constructor in the NDK).
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "avf/api/editor.h"          // ParamValue, EffectInstance (issue 0019)
#include "avf/base/base_sink.h"
#include "avf/core/buffer.h"
#include "avf/core/event.h"
#include "avf/platforms/android/types.h"

// Forward declarations — keep EGL/GLES out of the public header.
struct ASurfaceTexture;
struct ANativeWindow;
typedef void* EGLDisplay;       // NOLINT
typedef void* EGLContext;       // NOLINT
typedef void* EGLSurface;       // NOLINT
typedef void* EGLConfig;        // NOLINT

namespace avf {
namespace android {

class AndroidVideoFrameMeta;

// Built-in fragment-shader effect DEFINITIONS (CONTEXT: Effect Definition).
// Editor surfaces these via Editor::available_effects(). Keep the names short
// and stable — they're part of the public ClipDescriptor::effects vocabulary.
//
// "passthrough" copies OES → sampler2D unchanged. It's implicitly inserted as
// the first pass so the rest of the chain works on a normal sampler2D.
//
// Each definition declares the GLSL `uniform` slots it accepts via `params`
// (issue 0019 / ADR-0012). Zero-param effects (e.g. invert) ship with an empty
// schema; an effect grows a param by adding a ParamDecl whose name matches the
// shader's uniform identifier and whose default reproduces the previous
// param-less behaviour. EffectInstance::params overrides the declared
// defaults; values for keys not in the schema are silently ignored.
struct GLEffect {
    struct ParamDecl {
        const char* name;          // GLSL uniform name, e.g. "u_intensity"
        ParamValue  default_value; // applied when an instance omits this param
    };

    const char*            name;
    const char*            fragment_shader;
    std::vector<ParamDecl> params;
};

// Returns the list of built-in effect definitions. Stable across the process.
// The first entry ("passthrough") is informational; users typically omit it.
const std::vector<GLEffect>& builtin_effects() noexcept;

// Built-in two-sampler Transition DEFINITIONS (CONTEXT: Transition Definition;
// ADR-0030, gl-transitions model). A Transition is a two-input effect: its
// fragment shader samples `u_from` (outgoing picture) + `u_to` (incoming
// picture) over the canvas and combines them by `u_progress` (the core's scalar
// p ∈ [0,1]) plus any declared params. The shape mirrors GLEffect exactly (one
// linked program per name, lazily cached), so the Compositor reuses the same
// program-cache + param-bind machinery. Editor::available_transitions() surfaces
// the names; the demo picker lists them. Adding a transition is a new entry here
// — a name + a GLSL snippet — with no executor change.
struct GLTransition {
    const char*                      name;
    const char*                      fragment_shader;  // #version 300 es
    std::vector<GLEffect::ParamDecl> params;
};
const std::vector<GLTransition>& builtin_transitions() noexcept;

class AndroidGLVideoSink final : public BaseSink {
public:
    explicit AndroidGLVideoSink(std::string name);
    ~AndroidGLVideoSink() override;

    // App-provided display surface. Used as the eglCreateWindowSurface
    // target. Must be set BEFORE the sink enters READY (otherwise EGL
    // setup has nothing to point at).
    void set_display_surface(NativeWindowHandle window) noexcept {
        display_window_ = window;
    }

    // Live-rebind the display window WITHOUT tearing the sink down — the host
    // calls this when Android destroys + recreates the preview SurfaceView's
    // Surface (app background→foreground, or a media-picker Activity round-trip),
    // so the editor's EGL window surface goes stale but the Compositor, decoders
    // and timeline are all still fine. Thread-safe: stashes the new ANativeWindow
    // and wakes the render thread, which OWNS the EGL window surface and swaps it
    // in place (eglMakeCurrent(EGL_NO_SURFACE) → eglDestroySurface old →
    // eglCreateWindowSurface on the new window → re-present the last frame). Pass
    // nullptr to DETACH on a surface-destroyed callback: the render thread drops
    // its EGLSurface and stops swapping to the dead window until the next rebind,
    // so no draw ever targets a destroyed Surface. A no-op before the render
    // thread is up (set_display_surface seeds the first window for READY).
    void rebind_display_surface(NativeWindowHandle window) noexcept;

    // Ordered Clip Effect chain (CONTEXT: Effect Instance). Each entry's
    // `name` must be one of builtin_effects(); per-instance `params` override
    // the definition's defaults (issue 0019 / ADR-0012). Unknown names cause
    // change_state_ready_to_paused() to fail with NotSupported. An empty
    // vector is fine — the implicit OES→2D passthrough still runs so the raw
    // decoded frame is presented.
    void set_effects(std::vector<EffectInstance> effects) {
        std::lock_guard<std::mutex> lk(state_mu_);
        requested_effects_ = std::move(effects);
    }

    // Codec target. Only valid in PAUSED/PLAYING (after the SurfaceTexture
    // has been constructed). Returns nullptr until then.
    [[nodiscard]] NativeWindowHandle decoder_surface_window() const noexcept {
        return decoder_surface_window_;
    }

    // Pull-mode preview (experimental, default OFF). When enabled, the render
    // thread PULLS frames from the upstream queue (Pad::pull) instead of having
    // them pushed in via chain_fn → internal q_. This deletes one buffer + one
    // thread (q-v-render's drain Task). The upstream queue must be put in
    // Queue::Mode::Pull to match. Must be set BEFORE READY->PAUSED. Kept behind
    // a switch so the proven push path stays the A/B baseline.
    void set_pull_mode(bool enable) noexcept {
        pull_mode_.store(enable, std::memory_order_release);
    }

    // Stats.
    [[nodiscard]] uint64_t frames_rendered() const noexcept {
        return frames_rendered_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t frames_dropped() const noexcept {
        return frames_dropped_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t frame_acquire_spins() const noexcept {
        return frame_acquire_spins_.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t frame_acquire_misses() const noexcept {
        return frame_acquire_misses_.load(std::memory_order_acquire);
    }

    [[nodiscard]] ClockTime current_position() const noexcept;

    // Shared EGL handles, valid only AFTER the sink reaches PAUSED (the render
    // thread has run init_egl_and_gl_). A VideoTrackSource creates a context that
    // SHARES with egl_context() so its cached 2D textures can be presented
    // here without a copy. Returned as opaque void* to keep EGL out of callers.
    [[nodiscard]] void* egl_display() const noexcept { return egl_display_; }
    [[nodiscard]] void* egl_context() const noexcept { return egl_context_; }
    [[nodiscard]] void* egl_config()  const noexcept { return egl_config_; }

    // Present an external GL 2D texture (e.g. a VideoTrackSource scrub frame, living
    // in a context that shares with egl_context()) onto the display window.
    // Thread-safe: stashes the request and wakes the render thread, which owns
    // the window EGL surface and does the actual draw + swap. Intended for use
    // while preview is PAUSED (scrubbing); does not disturb the decode/pacing
    // path. The texture must stay valid until the next present request.
    void present_external_2d(uint32_t texture, int32_t width, int32_t height) noexcept;

    // The composite output texture the render thread is CURRENTLY sampling for
    // a scrub present (0 when idle). The Compositor consults this before it
    // reuses a ring-buffer output texture: it must never clear/redraw the slot
    // the sink is mid-blitting, or the sink samples a half-cleared (black)
    // texture and flashes a black frame — the exact race behind the
    // transition-scrub flash (compositor laps the lagging sink and clears the
    // very texture being presented). Set on the render thread around the draw;
    // read cross-thread by the Compositor. Acquire/release paired with the
    // draw so a non-zero value seen here means that texture is live.
    uint32_t presenting_texture() const noexcept {
        return presenting_tex_.load(std::memory_order_acquire);
    }

    // Present a black frame (clear the window to opaque black + swap). Used to
    // render timeline gaps between clips, where no track contributes a frame
    // (issue 0012). Same thread-safe stash-and-wake contract as
    // present_external_2d; no external texture is sampled.
    void present_black() noexcept;

    // Drop any pending scrub present. Call before destroying the external
    // texture's owning context (VideoTrackSource teardown) so the render thread
    // won't sample a dangling texture.
    void clear_scrub() noexcept {
        scrub_pending_.store(false, std::memory_order_release);
        scrub_black_.store(false, std::memory_order_release);
        scrub_tex_.store(0, std::memory_order_release);
    }

protected:
    StateChangeReturn change_state_ready_to_paused()   override;
    StateChangeReturn change_state_paused_to_playing() override;
    StateChangeReturn change_state_playing_to_paused() override;
    StateChangeReturn change_state_paused_to_ready()   override;

    FlowReturn preroll(const BufferPtr& buffer) override;
    FlowReturn render(const BufferPtr& buffer)  override;

private:
    // --- pad / event plumbing ---
    void install_pad_callbacks();
    static bool on_event(Pad* pad, EventPtr event);

    // --- queue between chain thread and render thread ---
    struct PendingFrame {
        BufferPtr buffer;          // keeps the meta alive
        ClockTime wall_target;     // CLOCK_MONOTONIC ns from base + running_time
        bool      is_preroll = false;
        uint32_t  flush_seqnum = 0;  // seqnum of the flush that armed this preroll
    };

    // chain → queue. Blocks the chain task until the render thread drains
    // a slot, or until flush / stop wakes us. Chain-side clock pacing in
    // render() means this is normally a sub-millisecond handshake; the
    // depth-1 queue keeps chain (clock-wait) and render thread (draw)
    // pipelined. Intentionally non-leaky so the back-pressure chain
    // (vsink → q-v-render → vdec → MediaCodec) stays intact.
    FlowReturn enqueue_frame(PendingFrame frame);

    // --- render thread ---
    void render_thread_main();        // push: drains the internal q_
    void render_thread_main_pull_();  // pull: drains the upstream queue directly

    // Shared per-frame processing (steps: release slot → acquire → draw →
    // pace → swap → async-done). Used by BOTH the push and pull render loops
    // so the deadlock-critical "release before pace" ordering has one home.
    void process_pending_frame_(PendingFrame& frame);

    // Pull-mode helper: turn a freshly pulled buffer into a PendingFrame using
    // the same pacing/PLL/rebase/drop-late logic as render(). Returns false if
    // the frame was dropped (late); the codec slot is released inside.
    bool build_render_frame_(const BufferPtr& buffer, PendingFrame& out);

    void watchdog_main();

    // Render-loop stages, recorded into render_stage_ before each step so
    // the watchdog can name the step the render thread is stuck in.
    enum class RenderStage : int {
        Idle = 0,        // waiting for a frame in q_cv_
        ReleaseSlot,     // AMediaCodec_releaseOutputBuffer(render=true)
        AcquireFrame,    // ASurfaceTexture_updateTexImage + getTimestamp
        Draw,            // draw_one_frame_
        Pace,            // sleeping to wall_target AFTER the slot was returned
        Swap,            // eglSwapBuffers
    };
    void set_render_stage_(RenderStage s) noexcept {
        render_stage_.store(static_cast<int>(s), std::memory_order_release);
        render_stage_ts_ns_.store(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count(),
            std::memory_order_release);
    }

    // EGL / GL setup helpers. All called from the render thread once it
    // owns the context.
    bool init_egl_and_gl_();
    void teardown_egl_and_gl_();

    // Render-thread half of rebind_display_surface(): swap egl_surface_ to
    // rebind_window_ (or detach to EGL_NO_SURFACE if it is null), re-querying the
    // window size and re-presenting the last frame. Only ever runs on the render
    // thread, which owns the EGL window surface.
    void apply_rebind_();
    bool compile_effect_chain_();
    void resize_fbo_chain_(int32_t width, int32_t height);

    struct EffectPass;  // defined below

    // Shared draw routine (issue 0003). Runs `root` (which samples `input_tex`
    // with `root_xform`) followed by the shared tail effect passes
    // (effect_passes_[1..N], always sampler2D, identity xform), ping-ponging
    // through the FBO chain and presenting the final pass to the window. Both
    // the live OES path and the external-2D (VideoTrackSource/scrub) path funnel
    // through here so a clip's effects render identically whether playing or
    // scrubbing. Runs on the render thread. Returns false on a GL error.
    // vid_w/vid_h are the source video's pixel dimensions, used to letterbox
    // the final window draw so the video keeps its aspect ratio (<=0 => fill).
    bool draw_chain_(const EffectPass& root, uint32_t input_tex,
                     const float* root_xform, int vid_w, int vid_h);

    // Per-frame draw of the live decode path: OES root → shared effect tail.
    // assumes updateTexImage just succeeded and oes_texture_ holds the frame.
    bool draw_one_frame_(const float oes_xform_4x4[16]);

    // Scrub/VideoTrackSource present: an external 2D texture (sampler2D) → shared
    // effect tail, via the sampler2D root program (present2d_root_). Effects
    // now apply on this path too (issue 0003). Runs on the render thread.
    bool draw_external_2d_(uint32_t texture);

    // If a present_external_2d() request is pending, draw it + swap. Called
    // from both render loops at their idle point. Returns true if it presented.
    bool maybe_present_scrub_();

    // Spin-wait until ASurfaceTexture_getTimestamp advances past
    // last_st_timestamp_ns_ or 5ms budget runs out. Returns true on a
    // confirmed new frame.
    bool wait_for_new_frame_locked_();

    // Audio-master PLL (mirrors AndroidVideoSink's logic). Returns the
    // adjusted base_time for the current frame.
    ClockTime apply_audio_pll_(ClockTime base, ClockTime running);

    // Cached caps width/height (set on first Caps event). Used to size
    // FBOs and to set the SurfaceTexture default buffer size.
    void apply_caps_(const CapsPtr& caps);

    // --- pacing model state (mostly mirrors AndroidVideoSink) ---
    mutable std::mutex pos_mu_;
    ClockTime          base_time_{kClockTimeNone};
    Segment            segment_{};
    std::atomic<bool>  need_rebase_{false};
    std::atomic<int64_t> rebase_time_ns_{0};

    // PLL (render-thread-only fields; no atomic needed).
    bool    pll_initialised_    = false;
    int64_t pll_base_offset_ns_ = 0;

    // Preroll / async-done bookkeeping.
    std::atomic<bool>     first_preroll_done_{false};
    std::atomic<bool>     pending_async_done_{false};
    std::atomic<uint32_t> last_flush_seqnum_{0};

    // Pull-mode "PLAYING requested" gate. Set true by the
    // PAUSED->PLAYING hook BEFORE the underlying Element state_
    // becomes Playing (the hook runs *before* state_.store inside
    // Element::change_state), so the render thread cannot rely on
    // current_state() to wake up promptly. Reading this atomic is
    // safe across both threads; the hook also notify_alls flush_cv_
    // so the parked render thread observes the change. Reset to
    // false on PLAYING->PAUSED and PAUSED->READY.
    std::atomic<bool>     playing_requested_{false};

    // Flushing flag + cv on which both render thread and EOS waiter sleep.
    std::atomic<bool>       flushing_{false};
    std::mutex              flush_mu_;
    std::condition_variable flush_cv_;
    std::atomic<int64_t>    last_render_ns_{0};

    // Stats.
    std::atomic<uint64_t> frames_rendered_{0};
    // Frames put on screen via the external-2D / compositor present path
    // (present_external_2d → maybe_present_scrub_). The timeline Compositor and
    // all seek/step go through here, NOT the SurfaceTexture path that bumps
    // frames_rendered_, so this is the real on-screen count for editor playback.
    std::atomic<uint64_t> external_presented_{0};
    std::atomic<uint64_t> frames_dropped_{0};
    std::atomic<uint64_t> render_calls_{0};
    std::atomic<uint64_t> frame_acquire_spins_{0};
    std::atomic<uint64_t> frame_acquire_misses_{0};

    // Diagnostics for "later freeze" investigation. All writes are
    // std::memory_order_release / reads acquire. last_*_wall_ns_ values
    // come from std::chrono::steady_clock so they're directly comparable
    // across the chain thread and the render thread.
    std::atomic<uint64_t> chain_calls_{0};
    std::atomic<uint64_t> late_drops_{0};
    std::atomic<uint64_t> long_pace_waits_{0};
    std::atomic<uint64_t> long_enqueue_waits_{0};
    std::atomic<uint64_t> long_swap_waits_{0};
    std::atomic<int64_t>  last_chain_wall_ns_{0};
    std::atomic<int64_t>  last_swap_wall_ns_{0};

    // Render-stage marker + watchdog. render_stage_ is one of RenderStage;
    // render_stage_ts_ns_ is when the stage was entered (steady_clock).
    // The watchdog warns if a non-Idle stage stays unchanged too long.
    std::atomic<int>      render_stage_{0};
    std::atomic<int64_t>  render_stage_ts_ns_{0};
    std::atomic<uint64_t> render_stage_frame_{0};
    std::thread           watchdog_thread_;
    std::atomic<bool>     watchdog_stop_{false};

    // --- configuration set from outside ---
    mutable std::mutex          state_mu_;
    NativeWindowHandle          display_window_ = nullptr;
    std::vector<EffectInstance> requested_effects_;

    // --- live surface rebind (background/foreground, picker round-trip) ---
    // The request is stashed under rebind_mu_ and serviced on the render thread
    // (apply_rebind_) so the EGL window surface is only ever touched by its
    // owning thread. rebind_window_ == nullptr means "detach" (drop the surface).
    std::mutex          rebind_mu_;
    NativeWindowHandle  rebind_window_ = nullptr;
    std::atomic<bool>   rebind_pending_{false};

    // Cached video caps (set from Caps event).
    int32_t caps_width_  = 0;
    int32_t caps_height_ = 0;

    // --- frame queue ---
    mutable std::mutex      q_mu_;
    std::condition_variable q_cv_;
    std::deque<PendingFrame> q_;
    bool                     q_stop_ = false;

    // --- render thread + EGL/GL handles ---
    std::thread render_thread_;
    std::atomic<bool> render_thread_started_{false};
    std::atomic<bool> pull_mode_{false};  // see set_pull_mode()

    // Lives entirely on render thread (no mutex needed once thread started).
    EGLDisplay egl_display_  = nullptr;
    EGLContext egl_context_  = nullptr;
    EGLSurface egl_surface_  = nullptr;
    EGLConfig  egl_config_   = nullptr;

    uint32_t oes_texture_  = 0;
    uint32_t quad_vbo_     = 0;
    int32_t  surface_w_    = 0;  // EGL window size
    int32_t  surface_h_    = 0;

    // Scrub present: a sampler2D passthrough program (distinct from the
    // OES-rooted effect chain) + the pending external texture request.
    uint32_t present2d_program_ = 0;
    int32_t  present2d_u_tex_   = -1;
    int32_t  present2d_u_xform_ = -1;
    int32_t  present2d_a_pos_   = -1;
    int32_t  present2d_a_uv_    = -1;
    std::atomic<uint32_t> scrub_tex_{0};
    std::atomic<int32_t>  scrub_w_{0};
    std::atomic<int32_t>  scrub_h_{0};
    std::atomic<bool>     scrub_pending_{false};
    // The composite output texture the render thread is actively blitting right
    // now (0 = idle). Published by maybe_present_scrub_ around the draw so the
    // Compositor's ring reuse can skip it (see presenting_texture()).
    std::atomic<uint32_t> presenting_tex_{0};
    // When set alongside scrub_pending_, the next scrub present clears to black
    // (a timeline gap) instead of drawing scrub_tex_ (issue 0012).
    std::atomic<bool>     scrub_black_{false};

    // SurfaceTexture / Surface — owned by us. JNI globals released on
    // teardown. ASurfaceTexture* is the native handle obtained via
    // ASurfaceTexture_fromSurfaceTexture; decoder_surface_window_ is the
    // ANativeWindow you'd hand to MediaCodec.
    void*               jni_surface_texture_global_ = nullptr;  // jobject
    void*               jni_surface_global_         = nullptr;  // jobject
    ASurfaceTexture*    surface_texture_            = nullptr;
    NativeWindowHandle  decoder_surface_window_     = nullptr;
    int64_t             last_st_timestamp_ns_       = -1;

    // Effect chain — compiled in render thread. Each entry is one
    // fragment-shader pass. The first pass always samples OES; subsequent
    // passes sample sampler2D from the previous FBO. Last pass renders to
    // EGL window framebuffer.
    //
    // `bound_params` carries one entry per ParamDecl on the effect definition
    // (issue 0019). The location is resolved at compile time
    // (compile_effect_chain_) and the value is the EffectInstance override or
    // the definition default; bind_pass_uniforms_ uniforms them per draw.
    struct BoundParam {
        int32_t    location = -1;
        ParamValue value{};
    };
    struct EffectPass {
        uint32_t                program  = 0;
        int32_t                 u_tex    = -1;
        int32_t                 u_xform  = -1;  // only used by pass 0 (OES)
        int32_t                 a_pos    = -1;
        int32_t                 a_uv     = -1;
        bool                    is_oes   = false;
        std::vector<BoundParam> bound_params;
    };
    std::vector<EffectPass> effect_passes_;

    // sampler2D root pass for the external-2D present path (issue 0003). Wraps
    // present2d_program_ as an EffectPass so draw_chain_ can use it as the root
    // before the shared effect tail. is_oes == false. Populated in
    // init_egl_and_gl_ alongside present2d_program_.
    EffectPass present2d_root_{};

    // Two ping-pong FBOs for inter-pass storage. Allocated lazily once we
    // know the video size.
    uint32_t fbo_[2]      = {0, 0};
    uint32_t fbo_tex_[2]  = {0, 0};
    int32_t  fbo_w_       = 0;
    int32_t  fbo_h_       = 0;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
