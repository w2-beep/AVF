#include "avf/platforms/android/android_gl_video_sink.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <android/surface_texture.h>
#include <android/surface_texture_jni.h>
#include <jni.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

#include "avf/core/aspect_fit.h"
#include "avf/core/audio_pll.h"
#include "avf/core/event.h"
#include "avf/core/logger.h"
#include "avf/core/message.h"
#include "avf/core/segment_running_time.h"
#include "avf/platforms/android/android_jvm.h"
#include "avf/platforms/android/android_video_frame_meta.h"
#include "avf/platforms/android/effect_shaders.h"  // kVertexShader/kFrag* GLSL
#include "avf/platforms/android/gl_surface_texture.h"
#include "avf/platforms/android/gl_util.h"  // shared GL primitives (issue 0023)
#include "avf/platforms/android/transition_shaders.h"  // kTxn* GLSL sources
#include "avf/system/clock.h"

namespace avf {
namespace android {

const char* const TAG = "avf::android::AndroidGLVideoSink";

namespace {

constexpr int64_t kDropLateUs            = 40'000;
constexpr int64_t kRebaseGraceNs         = 500'000'000;   // 500 ms
constexpr int64_t kEosTailGraceNs        = 50'000'000;    // 50 ms
constexpr int64_t kFrameAcquireBudgetNs  = 5'000'000;     // 5 ms spin budget
constexpr int64_t kPllHardResyncNs       = 80'000'000;
constexpr int64_t kPllMaxSlewPerFrameNs  = 250'000;
// Depth-1 handshake between chain_fn (clock-wait) and render thread (draw).
// Pacing happens on the chain task in render(), so this queue is purely an
// EGL-thread handoff — anything larger just lets stale "now"-frames queue
// up and re-introduces drift.
constexpr size_t  kMaxQueueDepth         = 1;

// --- shader sources --------------------------------------------------------
// Effect Definition GLSL (vertex + single-sampler fragment passes) lives in
// effect_shaders.h; two-sampler Transition Definition GLSL lives in
// transition_shaders.h (both included above). The registration tables below
// pair each kFrag*/kTxn* constant with its name + params.

// Full-screen quad lives in gl_util (kGlFullscreenQuad); shader compile/link
// reuse gl_compile_shader / gl_link_program (issue 0023). The vsink keeps its
// own VBO + window EGL surface + effect-chain ping-pong.

}  // namespace

// ---------------------------------------------------------------------------
// Built-in effects table
// ---------------------------------------------------------------------------
// Each entry is an Effect Definition (CONTEXT.md term: name + shader + param
// schema). After 0019 every definition carries a (possibly empty) param
// schema; the catalogue is uniform — there is no separate "param-less effect"
// code path. invert / passthrough ship with empty schemas; grayscale gains a
// single `u_intensity` float defaulting to 1.0 so historical callers see no
// visual change (ADR-0012).
const std::vector<GLEffect>& builtin_effects() noexcept {
    static const std::vector<GLEffect> kList = {
        { "passthrough", kFragPassthrough, {} },
        { "grayscale",   kFragGrayscale,
          { { "u_intensity", ParamValue::make_float(1.0f) } } },
        { "invert",      kFragInvert,      {} },
        // 剪映-style Effect Segment catalogue (ADR-0046). Static adjustment passes:
        { "vignette",    kFragVignette,
          { { "u_intensity", ParamValue::make_float(0.6f) } } },
        { "blur",        kFragBlur,
          { { "u_radius",    ParamValue::make_float(0.004f) } } },
        { "sharpen",     kFragSharpen,
          { { "u_amount",    ParamValue::make_float(1.0f) } } },
        { "mosaic",      kFragMosaic,
          { { "u_blocks",    ParamValue::make_float(48.0f) } } },
        { "chromatic",   kFragChromatic,
          { { "u_amount",    ParamValue::make_float(0.006f) } } },
        { "retro",       kFragRetro,
          { { "u_intensity", ParamValue::make_float(1.0f) } } },
        // Time-driven passes (read the engine-injected u_time, ADR-0046):
        { "strobe",      kFragStrobe,
          { { "u_rate",      ParamValue::make_float(8.0f) },
            { "u_min",       ParamValue::make_float(0.15f) } } },
        { "shake",       kFragShake,
          { { "u_amp",       ParamValue::make_float(0.012f) },
            { "u_freq",      ParamValue::make_float(6.0f) } } },
        { "pulse",       kFragPulse,
          { { "u_amp",       ParamValue::make_float(0.06f) },
            { "u_rate",      ParamValue::make_float(1.6f) } } },
    };
    return kList;
}

const std::vector<GLTransition>& builtin_transitions() noexcept {
    static const std::vector<GLTransition> kList = {
        { "dissolve",   kTxnDissolve,  {} },
        { "fade",       kTxnFade,      {} },
        { "wipe-right", kTxnWipeRight, {} },
        { "wipe-left",  kTxnWipeLeft,  {} },
        { "wipe-up",    kTxnWipeUp,    {} },
        { "wipe-down",  kTxnWipeDown,  {} },
        { "crosswarp",  kTxnCrossWarp, {} },
        { "directional-warp", kTxnDirectionalWarp,
          { { "u_direction", ParamValue::make_vec2(-1.0f, 1.0f) } } },
        { "wind",       kTxnWind,
          { { "u_size", ParamValue::make_float(0.2f) } } },
        { "ripple",     kTxnRipple,
          { { "u_amplitude", ParamValue::make_float(100.0f) },
            { "u_speed",     ParamValue::make_float(50.0f) } } },
        { "crosshatch", kTxnCrossHatch,
          { { "u_center",    ParamValue::make_vec2(0.5f, 0.5f) },
            { "u_threshold", ParamValue::make_float(3.0f) },
            { "u_fade_edge", ParamValue::make_float(0.1f) } } },
    };
    return kList;
}

namespace {

const GLEffect* find_effect(const std::string& name) noexcept {
    for (const auto& e : builtin_effects()) {
        if (name == e.name) return &e;
    }
    return nullptr;
}

}  // namespace

// ---------------------------------------------------------------------------
// ctor / dtor
// ---------------------------------------------------------------------------
AndroidGLVideoSink::AndroidGLVideoSink(std::string name) : BaseSink(std::move(name)) {
    install_pad_callbacks();
}

AndroidGLVideoSink::~AndroidGLVideoSink() {
    // Ensure render thread exits even on abnormal teardown.
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        q_stop_ = true;
    }
    q_cv_.notify_all();
    watchdog_stop_.store(true, std::memory_order_release);
    if (watchdog_thread_.joinable()) {
        watchdog_thread_.join();
    }
    if (render_thread_.joinable()) {
        render_thread_.join();
    }
    // EGL/SurfaceTexture cleanup was already done in change_state_paused_to_ready.
    // Defensive: if user forgot a state walk-down, leak rather than crash —
    // these resources cannot be destroyed off the render thread anyway.
}

// ---------------------------------------------------------------------------
// Pad callbacks
// ---------------------------------------------------------------------------
void AndroidGLVideoSink::install_pad_callbacks() {
    sink_pad_->set_chain_fn([](Pad* pad, BufferPtr buffer) {
        auto* self = static_cast<AndroidGLVideoSink*>(pad->owner());
        return self->current_state() == State::Playing ? self->render(buffer)
                                                       : self->preroll(buffer);
    });
    sink_pad_->set_event_fn(&AndroidGLVideoSink::on_event);
}

bool AndroidGLVideoSink::on_event(Pad* pad, EventPtr event) {
    auto* self = static_cast<AndroidGLVideoSink*>(pad->owner());
    if (!event) return false;
    AVF_INFO(TAG, "on_event type=%d", static_cast<int>(event->type()));
    switch (event->type()) {
        case EventType::Caps:
            self->apply_caps_(event->caps());
            return true;
        case EventType::Eos: {
            auto*         clk       = self->clock();
            const int64_t target_ns = self->last_render_ns_.load(std::memory_order_acquire);
            if (clk && target_ns > 0) {
                const int64_t now_ns  = clk->now().nanoseconds();
                const int64_t wait_ns = (target_ns + kEosTailGraceNs) - now_ns;
                if (wait_ns > 0) {
                    std::unique_lock<std::mutex> lk(self->flush_mu_);
                    self->flush_cv_.wait_for(
                        lk, std::chrono::nanoseconds(wait_ns),
                        [self] {
                            return self->flushing_.load(std::memory_order_acquire);
                        });
                }
            }
            AVF_INFO(TAG, "eos: posting Message::Eos");
            self->post_message(Message::make_eos(self));
            return true;
        }
        case EventType::FlushStart: {
            {
                std::lock_guard<std::mutex> lk(self->flush_mu_);
                self->flushing_.store(true, std::memory_order_release);
            }
            self->flush_cv_.notify_all();
            // Drain pending frames; the render thread will drop them on
            // its next wakeup. Releasing meta with render=false hands
            // codec slots back without queueing into the SurfaceTexture.
            {
                std::lock_guard<std::mutex> lk(self->q_mu_);
                for (auto& f : self->q_) {
                    if (f.buffer) {
                        if (auto* m = find_meta<AndroidVideoFrameMeta>(f.buffer)) {
                            m->release_now(/*render=*/false);
                        }
                    }
                }
                self->q_.clear();
            }
            self->q_cv_.notify_all();
            self->frames_rendered_.store(0, std::memory_order_release);
            self->external_presented_.store(0, std::memory_order_release);
            self->frames_dropped_.store(0, std::memory_order_release);
            return true;
        }
        case EventType::FlushStop: {
            self->need_rebase_.store(true, std::memory_order_release);
            self->last_flush_seqnum_.store(event->seqnum(),
                                           std::memory_order_release);
            self->pending_async_done_.store(true, std::memory_order_release);
            self->first_preroll_done_.store(false, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(self->flush_mu_);
                self->flushing_.store(false, std::memory_order_release);
            }
            self->flush_cv_.notify_all();
            return true;
        }
        case EventType::Segment: {
            std::lock_guard<std::mutex> lk(self->pos_mu_);
            self->segment_ = event->segment();
            self->need_rebase_.store(true, std::memory_order_release);
            return true;
        }
        default:
            return true;
    }
}

void AndroidGLVideoSink::apply_caps_(const CapsPtr& caps) {
    if (!caps || caps->is_empty()) return;
    const auto& s = caps->structure_at(0);
    if (const auto* w = s.find("width"); w && w->is<int64_t>()) {
        caps_width_ = static_cast<int32_t>(w->as<int64_t>());
    }
    if (const auto* h = s.find("height"); h && h->is<int64_t>()) {
        caps_height_ = static_cast<int32_t>(h->as<int64_t>());
    }
    AVF_INFO(TAG, "caps: %dx%d", caps_width_, caps_height_);

    // The initial size is set on SurfaceTexture itself before its Surface is
    // handed to the producer. Keep this native-window update only for a
    // decoder that renegotiates caps after the SurfaceTexture already exists.
    // It is not the Camera2 preview-size mechanism.
    if (decoder_surface_window_ && caps_width_ > 0 && caps_height_ > 0) {
        ANativeWindow_setBuffersGeometry(
            static_cast<ANativeWindow*>(decoder_surface_window_),
            caps_width_, caps_height_, /*format=*/0);
    }
}

// ---------------------------------------------------------------------------
// State machine
// ---------------------------------------------------------------------------
StateChangeReturn AndroidGLVideoSink::change_state_ready_to_paused() {
    if (!display_window_) {
        AVF_ERROR(TAG, "no display surface set; cannot init EGL");
        return StateChangeReturn::Failure;
    }
    // Validate effect names early so we fail fast (rather than a cryptic
    // GL error 50 ms later inside the render thread).
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        for (const auto& inst : requested_effects_) {
            if (!find_effect(inst.name)) {
                AVF_ERROR(TAG, "unknown effect: %s", inst.name.c_str());
                return StateChangeReturn::Failure;
            }
        }
    }

    flushing_.store(false, std::memory_order_release);
    first_preroll_done_.store(false, std::memory_order_release);
    pending_async_done_.store(true, std::memory_order_release);
    last_flush_seqnum_.store(0, std::memory_order_release);
    last_render_ns_.store(0, std::memory_order_release);
    rebase_time_ns_.store(0, std::memory_order_release);
    pll_initialised_ = false;
    last_st_timestamp_ns_ = -1;
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        q_stop_ = false;
        q_.clear();
    }

    // Bring up the render thread synchronously: it does EGL init + JNI
    // SurfaceTexture construction and then signals back so we can hand
    // the decoder_surface_window_ to the caller.
    std::mutex              ready_mu;
    std::condition_variable ready_cv;
    bool                    ready_done = false;
    bool                    ready_ok   = false;

    render_thread_started_.store(false, std::memory_order_release);
    render_thread_ = std::thread([this, &ready_mu, &ready_cv, &ready_done, &ready_ok] {
        bool init_ok = init_egl_and_gl_();
        if (init_ok) init_ok = compile_effect_chain_();
        {
            std::lock_guard<std::mutex> lk(ready_mu);
            ready_ok   = init_ok;
            ready_done = true;
        }
        ready_cv.notify_all();
        if (!init_ok) return;
        render_thread_started_.store(true, std::memory_order_release);
        if (pull_mode_.load(std::memory_order_acquire)) {
            render_thread_main_pull_();
        } else {
            render_thread_main();
        }
    });
    {
        std::unique_lock<std::mutex> lk(ready_mu);
        ready_cv.wait(lk, [&] { return ready_done; });
    }

    if (!ready_ok) {
        // Drain the failed render thread.
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            q_stop_ = true;
        }
        q_cv_.notify_all();
        if (render_thread_.joinable()) render_thread_.join();
        AVF_ERROR(TAG, "render thread init failed");
        return StateChangeReturn::Failure;
    }

    watchdog_stop_.store(false, std::memory_order_release);
    set_render_stage_(RenderStage::Idle);
    watchdog_thread_ = std::thread([this] { watchdog_main(); });

    return StateChangeReturn::Async;
}

StateChangeReturn AndroidGLVideoSink::change_state_paused_to_playing() {
    need_rebase_.store(true, std::memory_order_release);
    // Wake the pull render thread if it parked on "PAUSED after preroll".
    // The flag must be set BEFORE notify_all so the predicate observes it;
    // we cannot rely on Element::state_ here because Element::change_state
    // only stores the new state AFTER this hook returns.
    playing_requested_.store(true, std::memory_order_release);
    flush_cv_.notify_all();
    AVF_INFO(TAG, "vsink PAUSED -> PLAYING: need_rebase armed, render thread woken");
    return StateChangeReturn::Success;
}

StateChangeReturn AndroidGLVideoSink::change_state_playing_to_paused() {
    // Re-arm the PAUSED park gate. After re-entering PAUSED the pull render
    // thread will park again on its next iteration (once the in-flight frame,
    // if any, completes).
    playing_requested_.store(false, std::memory_order_release);
    AVF_INFO(TAG, "vsink PLAYING -> PAUSED: render thread will park on next iter");
    return StateChangeReturn::Success;
}

StateChangeReturn AndroidGLVideoSink::change_state_paused_to_ready() {
    frames_rendered_.store(0, std::memory_order_release);
    external_presented_.store(0, std::memory_order_release);
    frames_dropped_.store(0, std::memory_order_release);
    last_render_ns_.store(0, std::memory_order_release);
    rebase_time_ns_.store(0, std::memory_order_release);
    pending_async_done_.store(false, std::memory_order_release);
    last_flush_seqnum_.store(0, std::memory_order_release);
    first_preroll_done_.store(false, std::memory_order_release);
    playing_requested_.store(false, std::memory_order_release);
    pll_initialised_ = false;
    {
        std::lock_guard<std::mutex> lk(pos_mu_);
        base_time_ = kClockTimeNone;
        segment_   = Segment{};
    }
    // Wake EOS wait + render thread.
    {
        std::lock_guard<std::mutex> lk(flush_mu_);
        flushing_.store(true, std::memory_order_release);
    }
    flush_cv_.notify_all();
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        q_stop_ = true;
        // Drop any queued frames; render thread won't get to them.
        for (auto& f : q_) {
            if (f.buffer) {
                if (auto* m = find_meta<AndroidVideoFrameMeta>(f.buffer)) {
                    m->release_now(/*render=*/false);
                }
            }
        }
        q_.clear();
    }
    q_cv_.notify_all();
    // Stop the watchdog before we (potentially) block joining the render
    // thread, so it doesn't keep firing during a slow teardown.
    watchdog_stop_.store(true, std::memory_order_release);
    if (watchdog_thread_.joinable()) watchdog_thread_.join();
    if (render_thread_.joinable()) render_thread_.join();
    return StateChangeReturn::Success;
}

// ---------------------------------------------------------------------------
// chain — preroll / render
// ---------------------------------------------------------------------------
FlowReturn AndroidGLVideoSink::preroll(const BufferPtr& buffer) {
    if (!buffer) return FlowReturn::Ok;
    // First preroll buffer: surface it immediately as the preview frame.
    // Subsequent preroll buffers (rare; defensive) are dropped.
    if (!first_preroll_done_.load(std::memory_order_acquire)) {
        PendingFrame frame;
        frame.buffer       = buffer;
        frame.wall_target  = ClockTime(0);  // "render ASAP"
        frame.is_preroll   = true;
        frame.flush_seqnum = last_flush_seqnum_.load(std::memory_order_acquire);
        return enqueue_frame(std::move(frame));
    }
    // Same reasoning as AndroidVideoSink::preroll: don't block here. Return
    // the codec slot without queueing the frame; the displayed image stays
    // whatever the SurfaceTexture last latched.
    if (auto* meta = find_meta<AndroidVideoFrameMeta>(buffer)) {
        meta->release_now(/*render=*/false);
    }
    return FlowReturn::Ok;
}

FlowReturn AndroidGLVideoSink::render(const BufferPtr& buffer) {
    if (!buffer) return FlowReturn::Ok;
    // Heartbeat ping: the render thread's watchdog reads this to detect
    // "chain stopped being called" vs "render thread blocked" stalls.
    const int64_t chain_now_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    last_chain_wall_ns_.store(chain_now_ns, std::memory_order_release);
    const uint64_t cn = chain_calls_.fetch_add(1, std::memory_order_relaxed) + 1;
    if (cn <= 5 || (cn % 30) == 0) {
        AVF_INFO(TAG, "render: chain #%llu pts=%lldms",
                 (unsigned long long)cn,
                 (long long)(buffer->pts.is_valid() ? buffer->pts.milliseconds() : -1));
    }

    auto* clk = clock();
    ClockTime base_time_local;
    Segment   segment_local;
    {
        std::lock_guard<std::mutex> lk(pos_mu_);
        base_time_local = base_time_;
        segment_local   = segment_;
    }
    const ClockTime running = segment_running_time(segment_local, buffer->pts);
    if (!clk || !running.is_valid()) {
        // Nothing we can pace against — render ASAP.
        PendingFrame frame;
        frame.buffer      = buffer;
        frame.wall_target = ClockTime(0);
        return enqueue_frame(std::move(frame));
    }

    // First render() after a rebase needs to fix the base_time. We do it
    // here (rather than in the render thread) so wall_target on the queue
    // is already absolute; the render thread doesn't need to revisit
    // base_time on dequeue.
    if (need_rebase_.exchange(false, std::memory_order_acq_rel) ||
        !base_time_local.is_valid()) {
        const ClockTime now_rebase = clk->now();
        base_time_local            = now_rebase - running;
        {
            std::lock_guard<std::mutex> lk(pos_mu_);
            base_time_ = base_time_local;
        }
        rebase_time_ns_.store(now_rebase.nanoseconds(),
                              std::memory_order_release);
        pll_initialised_ = false;
    }

    // PLL slew (audio-master). Same formula as AndroidVideoSink.
    base_time_local = apply_audio_pll_(base_time_local, running);

    const ClockTime wall_target = base_time_local + running;
    const ClockTime now_t       = clk->now();
    const int64_t   late_us     = (now_t - wall_target).microseconds();
    const int64_t   rebase_ns   = rebase_time_ns_.load(std::memory_order_acquire);
    const bool      in_grace    = rebase_ns != 0 &&
                                  (now_t.nanoseconds() - rebase_ns) < kRebaseGraceNs;
    if (late_us > kDropLateUs && !in_grace) {
        if (auto* meta = find_meta<AndroidVideoFrameMeta>(buffer)) {
            meta->release_now(/*render=*/false);
        }
        const uint64_t fd = frames_dropped_.fetch_add(1, std::memory_order_release) + 1;
        const uint64_t ld = late_drops_.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ld <= 5 || (ld % 30) == 0) {
            AVF_WARN(TAG,
                     "render: late-drop ld#%llu (total dropped=%llu) pts=%lldms "
                     "late=%lldms (threshold=%lldus)",
                     (unsigned long long)ld,
                     (unsigned long long)fd,
                     (long long)(buffer->pts.is_valid()
                                     ? buffer->pts.milliseconds() : -1),
                     (long long)(late_us / 1000),
                     (long long)kDropLateUs);
        }
        return FlowReturn::Ok;
    }

    // INVARIANT: never pace while holding a codec output slot. We used to
    // block here (chain task) for (wall_target - now) with the buffer — and
    // therefore its MediaCodec output slot — still pinned. Under decode-ahead
    // that pins q-v-render + the chain frame across a full frame period, which
    // exhausts the shallow codec output pool and deadlocks
    // releaseOutputBuffer (the codec ALooper can't dequeue a free slot). So we
    // hand the frame straight to the render thread WITHOUT waiting; pacing now
    // happens there, AFTER the slot is returned in release_now(). The
    // back-pressure chain (vsink → q-v-render → vdec → MediaCodec) stays intact
    // because the render thread's per-frame pace throttles how fast it drains
    // the depth-1 queue, which blocks this chain task in enqueue_frame()
    // instead — but with at most one in-transit slot pinned, never the whole
    // queue across a wait.
    PendingFrame frame;
    frame.buffer      = buffer;
    frame.wall_target = wall_target;
    return enqueue_frame(std::move(frame));
}

ClockTime AndroidGLVideoSink::apply_audio_pll_(ClockTime base, ClockTime running) {
    (void)running;  // unused; kept for symmetry with AndroidVideoSink
    auto* clk = clock();
    if (!clk) return base;
    int64_t a_sys = 0, a_pos = 0;
    int32_t a_rate = 0;
    if (!clk->sync_anchor(&a_sys, &a_pos, &a_rate) || a_rate <= 0) return base;

    // PLL control law (origin / grace / slew-vs-resync) lives in core/audio_pll.
    const int64_t audio_origin_ns = audio_pll_origin_ns(a_sys, a_pos, a_rate);
    const int64_t cur_base_ns      = base.nanoseconds();

    // PLL re-anchor grace window.
    //
    // After PAUSED -> PLAYING (or seek / first preroll) we just rebased
    // base_time = now - running. The audio anchor, however, may still be
    // settling: AAudio's getTimestamp() commonly hands back the frozen
    // pre-pause (a_pos, a_sys) for the first one or two polls before the
    // device produces a fresh sample. If we captured pll_base_offset_ns_
    // against that stale anchor and then took the next, freshly-updated
    // sample at face value, audio_origin would jump forward by exactly the
    // pause duration -> drift = -pause_duration -> hard resync shoves
    // base_time that far into the future. Subsequent frames' wall_target
    // sit ~pause_duration ahead of now, pacing waits, q-v-render fills,
    // codec ALooper blocks, vdec feed_one_input times out and the in-
    // flight GOP gets shredded -> garbled output on resume.
    //
    // Inside the grace window we re-pin pll_base_offset_ns_ against the
    // freshest anchor we see and skip drift correction entirely; by the
    // time the window closes, whatever offset is stored was captured
    // against a settled sample and normal slew / hard-resync semantics
    // resume.
    const int64_t now_ns    = clk->now().nanoseconds();
    const int64_t rebase_ns = rebase_time_ns_.load(std::memory_order_acquire);
    const bool    in_grace  = audio_pll_in_grace(rebase_ns, now_ns, kRebaseGraceNs);

    if (!pll_initialised_ || in_grace) {
        pll_base_offset_ns_ = cur_base_ns - audio_origin_ns;
        pll_initialised_    = true;
        return base;
    }

    const AudioPllCorrection corr = audio_pll_correct(
        cur_base_ns, audio_origin_ns, pll_base_offset_ns_,
        {kPllHardResyncNs, kPllMaxSlewPerFrameNs});
    if (corr.hard_resync) {
        // Outside the grace window a >80ms jump is suspicious — log it so
        // we can spot lingering anchor glitches in steady-state playback.
        AVF_WARN(TAG,
                 "PLL hard resync: cur_base=%lld audio_origin=%lld drift=%lldms "
                 "-> %lld",
                 (long long)cur_base_ns, (long long)audio_origin_ns,
                 (long long)(corr.drift_ns / 1'000'000LL),
                 (long long)corr.new_base_ns);
    }
    if (corr.new_base_ns != cur_base_ns) {
        ClockTime new_base = ClockTime(corr.new_base_ns);
        std::lock_guard<std::mutex> lk(pos_mu_);
        base_time_ = new_base;
        return new_base;
    }
    return base;
}

FlowReturn AndroidGLVideoSink::enqueue_frame(PendingFrame frame) {
    std::unique_lock<std::mutex> lk(q_mu_);
    // Block the chain task until the render thread drains a slot, or until
    // a flush / stop wakes us. Pacing now lives on the render thread (it
    // sleeps to wall_target between popping frames), so this wait is the new
    // home of the back-pressure chain (vsink → q-v-render → vdec →
    // MediaCodec): it routinely blocks for ~one frame period while the render
    // thread paces. Crucially the chain holds only ONE in-transit codec slot
    // here — never the whole queue across a wait — so the codec pool can't be
    // exhausted the way the old chain-side pacing exhausted it.
    const auto wait_start = std::chrono::steady_clock::now();
    q_cv_.wait(lk, [this] {
        return q_.size() < kMaxQueueDepth || q_stop_ ||
               flushing_.load(std::memory_order_acquire);
    });
    const int64_t waited_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - wait_start).count();
    // ~one frame period (≤~42ms at 24fps) is now NORMAL here. Only > 150ms
    // signals the render thread is genuinely not draining (stuck in swap /
    // updateTexImage hang / GL deadlock) rather than just pacing.
    if (waited_ms > 150) {
        const uint64_t lw =
            long_enqueue_waits_.fetch_add(1, std::memory_order_relaxed) + 1;
        if (lw <= 5 || (lw % 30) == 0) {
            AVF_WARN(TAG,
                     "enqueue_frame: long wait #%llu = %lldms (q.size=%zu) — "
                     "render thread may be stalled",
                     (unsigned long long)lw, (long long)waited_ms, q_.size());
        }
    }
    if (q_stop_ || flushing_.load(std::memory_order_acquire)) {
        if (frame.buffer) {
            if (auto* m = find_meta<AndroidVideoFrameMeta>(frame.buffer)) {
                m->release_now(/*render=*/false);
            }
        }
        return FlowReturn::Flushing;
    }
    q_.push_back(std::move(frame));
    lk.unlock();
    q_cv_.notify_one();
    return FlowReturn::Ok;
}

ClockTime AndroidGLVideoSink::current_position() const noexcept {
    auto* clk = clock();
    if (!clk) return kClockTimeNone;
    ClockTime base_time_local;
    Segment   segment_local;
    {
        std::lock_guard<std::mutex> lk(pos_mu_);
        base_time_local = base_time_;
        segment_local   = segment_;
    }
    if (!base_time_local.is_valid()) return kClockTimeNone;
    // clock -> position (rate-aware inverse) lives in core/segment_running_time.
    return segment_position(segment_local, base_time_local, clk->now());
}

// ---------------------------------------------------------------------------
// EGL / GL setup (render thread)
// ---------------------------------------------------------------------------
bool AndroidGLVideoSink::init_egl_and_gl_() {
    EnvAttacher att;
    if (!att.ok()) {
        AVF_ERROR(TAG, "no JavaVM registered (call avf::android::set_jvm)");
        return false;
    }
    JNIEnv* env = att.env();

    egl_display_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (egl_display_ == EGL_NO_DISPLAY) {
        AVF_ERROR(TAG, "eglGetDisplay failed");
        return false;
    }
    EGLint maj = 0, min = 0;
    if (!eglInitialize(egl_display_, &maj, &min)) {
        AVF_ERROR(TAG, "eglInitialize failed: 0x%x", eglGetError());
        return false;
    }
    AVF_INFO(TAG, "EGL %d.%d", maj, min);

    const EGLint cfg_attrs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 0, EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0,
        EGL_NONE,
    };
    EGLint num = 0;
    if (!eglChooseConfig(egl_display_, cfg_attrs, &egl_config_, 1, &num) || num < 1) {
        AVF_ERROR(TAG, "eglChooseConfig failed: 0x%x", eglGetError());
        return false;
    }

    const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    egl_context_ = eglCreateContext(egl_display_, egl_config_, EGL_NO_CONTEXT, ctx_attrs);
    if (egl_context_ == EGL_NO_CONTEXT) {
        AVF_ERROR(TAG, "eglCreateContext failed: 0x%x", eglGetError());
        return false;
    }

    egl_surface_ = eglCreateWindowSurface(egl_display_, egl_config_,
                                          static_cast<ANativeWindow*>(display_window_),
                                          nullptr);
    if (egl_surface_ == EGL_NO_SURFACE) {
        AVF_ERROR(TAG, "eglCreateWindowSurface failed: 0x%x", eglGetError());
        return false;
    }
    if (!eglMakeCurrent(egl_display_, egl_surface_, egl_surface_, egl_context_)) {
        AVF_ERROR(TAG, "eglMakeCurrent failed: 0x%x", eglGetError());
        return false;
    }
    eglQuerySurface(egl_display_, egl_surface_, EGL_WIDTH,  &surface_w_);
    eglQuerySurface(egl_display_, egl_surface_, EGL_HEIGHT, &surface_h_);
    AVF_INFO(TAG, "display surface: %dx%d", surface_w_, surface_h_);

    // Generate the OES texture used as the SurfaceTexture destination.
    GLuint tex = 0;
    glGenTextures(1, &tex);
    oes_texture_ = tex;
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, oes_texture_);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S,     GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T,     GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);

    GLuint vbo = 0;
    glGenBuffers(1, &vbo);
    quad_vbo_ = vbo;
    glBindBuffer(GL_ARRAY_BUFFER, quad_vbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(kGlFullscreenQuad), kGlFullscreenQuad, GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    // Dedicated sampler2D passthrough program for scrub present (external
    // VideoTrackSource textures), kept separate from the OES-rooted effect chain.
    {
        GLuint vs2 = gl_compile_shader(GL_VERTEX_SHADER, kVertexShader);
        GLuint fs2 = gl_compile_shader(GL_FRAGMENT_SHADER, kFragPassthrough);
        if (vs2 && fs2) {
            present2d_program_ = gl_link_program(vs2, fs2);
        }
        if (vs2) glDeleteShader(vs2);
        if (fs2) glDeleteShader(fs2);
        if (present2d_program_) {
            present2d_u_tex_   = glGetUniformLocation(present2d_program_, "u_tex");
            present2d_u_xform_ = glGetUniformLocation(present2d_program_, "u_xform");
            present2d_a_pos_   = glGetAttribLocation(present2d_program_, "a_pos");
            present2d_a_uv_    = glGetAttribLocation(present2d_program_, "a_uv");
            // Wrap it as the sampler2D root pass for draw_chain_ (issue 0003).
            present2d_root_.program = present2d_program_;
            present2d_root_.u_tex   = present2d_u_tex_;
            present2d_root_.u_xform = present2d_u_xform_;
            present2d_root_.a_pos   = present2d_a_pos_;
            present2d_root_.a_uv    = present2d_a_uv_;
            present2d_root_.is_oes  = false;
        } else {
            AVF_WARN(TAG, "present2d program link failed; scrub present disabled");
        }
    }

    // SurfaceTexture + Surface + ANativeWindow + ASurfaceTexture. Shared with
    // VideoTrackSource via this helper so the fiddly JNI lives in exactly one place.
    DecoderSurfaceTexture st;
    if (!create_decoder_surface_texture(env, oes_texture_,
                                        caps_width_, caps_height_, st)) {
        release_decoder_surface_texture(env, st);
        return false;
    }
    jni_surface_texture_global_ = st.jni_surface_texture_global;
    jni_surface_global_         = st.jni_surface_global;
    surface_texture_            = st.surface_texture;
    decoder_surface_window_     = st.decoder_window;

    AVF_INFO(TAG, "EGL/SurfaceTexture init ok, decoder_win=%p",
             (void*)decoder_surface_window_);
    return true;
}

void AndroidGLVideoSink::teardown_egl_and_gl_() {
    EnvAttacher att;

    DecoderSurfaceTexture st;
    st.surface_texture            = surface_texture_;
    st.decoder_window             = decoder_surface_window_;
    st.jni_surface_global         = jni_surface_global_;
    st.jni_surface_texture_global = jni_surface_texture_global_;
    release_decoder_surface_texture(att.ok() ? att.env() : nullptr, st);
    surface_texture_            = nullptr;
    decoder_surface_window_     = nullptr;
    jni_surface_global_         = nullptr;
    jni_surface_texture_global_ = nullptr;

    // GL teardown — needs the context current against a surface. If we were torn
    // down while DETACHED (egl_surface_ == EGL_NO_SURFACE after a rebind to no
    // window) the context can't be made current portably, so skip the explicit
    // glDelete*: eglDestroyContext below frees every GL object the context owned
    // anyway. Either way clear the CPU-side handles so we don't reuse stale ids.
    const bool have_surface = egl_surface_ != EGL_NO_SURFACE;
    if (have_surface && egl_display_ && egl_context_ != EGL_NO_CONTEXT) {
        eglMakeCurrent(egl_display_, egl_surface_, egl_surface_, egl_context_);
        for (auto& pass : effect_passes_) {
            if (pass.program) glDeleteProgram(pass.program);
        }
        if (present2d_program_) glDeleteProgram(present2d_program_);
        for (int i = 0; i < 2; ++i) {
            if (fbo_[i])     glDeleteFramebuffers(1, &fbo_[i]);
            if (fbo_tex_[i]) glDeleteTextures   (1, &fbo_tex_[i]);
        }
        if (quad_vbo_)    glDeleteBuffers (1, &quad_vbo_);
        if (oes_texture_) glDeleteTextures(1, &oes_texture_);
    }
    present2d_program_ = 0;
    present2d_root_    = {};
    effect_passes_.clear();
    for (int i = 0; i < 2; ++i) { fbo_[i] = 0; fbo_tex_[i] = 0; }
    quad_vbo_    = 0;
    oes_texture_ = 0;

    if (egl_display_) {
        eglMakeCurrent(egl_display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (egl_surface_ != EGL_NO_SURFACE) {
            eglDestroySurface(egl_display_, egl_surface_);
            egl_surface_ = EGL_NO_SURFACE;
        }
        if (egl_context_ != EGL_NO_CONTEXT) {
            eglDestroyContext(egl_display_, egl_context_);
            egl_context_ = EGL_NO_CONTEXT;
        }
        eglTerminate(egl_display_);
        egl_display_ = EGL_NO_DISPLAY;
    }
}

bool AndroidGLVideoSink::compile_effect_chain_() {
    GLuint vs = gl_compile_shader(GL_VERTEX_SHADER, kVertexShader);
    if (!vs) return false;

    // Always-on pass 0: OES → 2D (we need a "raw" copy of the OES texture
    // so the rest of the chain can operate on sampler2D).
    {
        GLuint fs = gl_compile_shader(GL_FRAGMENT_SHADER, kFragOES);
        if (!fs) { glDeleteShader(vs); return false; }
        EffectPass p;
        p.program = gl_link_program(vs, fs);
        glDeleteShader(fs);
        if (!p.program) { glDeleteShader(vs); return false; }
        p.is_oes  = true;
        p.a_pos   = glGetAttribLocation (p.program, "a_pos");
        p.a_uv    = glGetAttribLocation (p.program, "a_uv");
        p.u_tex   = glGetUniformLocation(p.program, "u_tex");
        p.u_xform = glGetUniformLocation(p.program, "u_xform");
        effect_passes_.push_back(p);
    }

    std::vector<EffectInstance> effects_copy;
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        effects_copy = requested_effects_;
    }
    for (const auto& inst : effects_copy) {
        const GLEffect* e = find_effect(inst.name);
        if (!e) {
            glDeleteShader(vs);
            AVF_ERROR(TAG, "effect compile: unknown name %s", inst.name.c_str());
            return false;
        }
        GLuint fs = gl_compile_shader(GL_FRAGMENT_SHADER, e->fragment_shader);
        if (!fs) { glDeleteShader(vs); return false; }
        EffectPass p;
        p.program = gl_link_program(vs, fs);
        glDeleteShader(fs);
        if (!p.program) { glDeleteShader(vs); return false; }
        p.is_oes  = false;
        p.a_pos   = glGetAttribLocation (p.program, "a_pos");
        p.a_uv    = glGetAttribLocation (p.program, "a_uv");
        p.u_tex   = glGetUniformLocation(p.program, "u_tex");
        p.u_xform = glGetUniformLocation(p.program, "u_xform");
        // Resolve each declared parameter once at link time (issue 0019 /
        // ADR-0012): location from the linked program, value from the
        // EffectInstance override or the definition's default.
        p.bound_params.reserve(e->params.size());
        for (const auto& d : e->params) {
            BoundParam bp;
            bp.location = glGetUniformLocation(p.program, d.name);
            const auto it = inst.params.find(d.name);
            bp.value = (it != inst.params.end()) ? it->second
                                                  : d.default_value;
            p.bound_params.push_back(bp);
        }
        effect_passes_.push_back(std::move(p));
    }
    glDeleteShader(vs);
    AVF_INFO(TAG, "effect chain compiled: %zu passes", effect_passes_.size());
    return true;
}

void AndroidGLVideoSink::resize_fbo_chain_(int32_t w, int32_t h) {
    if (w <= 0 || h <= 0) return;
    if (w == fbo_w_ && h == fbo_h_ && fbo_[0] && fbo_[1]) return;
    fbo_w_ = w; fbo_h_ = h;
    for (int i = 0; i < 2; ++i) {
        if (!fbo_[i])     glGenFramebuffers(1, &fbo_[i]);
        if (!fbo_tex_[i]) glGenTextures   (1, &fbo_tex_[i]);
        glBindTexture(GL_TEXTURE_2D, fbo_tex_[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S,     GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T,     GL_CLAMP_TO_EDGE);

        glBindFramebuffer(GL_FRAMEBUFFER, fbo_[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, fbo_tex_[i], 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            AVF_ERROR(TAG, "FBO %d incomplete", i);
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
}

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------
namespace {
void identity_matrix(float* m16) noexcept {
    std::memset(m16, 0, sizeof(float) * 16);
    m16[0] = m16[5] = m16[10] = m16[15] = 1.0f;
}
}  // namespace

bool AndroidGLVideoSink::draw_chain_(const EffectPass& root, uint32_t input_tex,
                                     const float* root_xform, int vid_w, int vid_h) {
    if (!root.program || !input_tex) return false;

    // The shared effect tail is effect_passes_[1..N] (pass 0 is the live OES
    // root, which the 2D path replaces with `root`). Total passes the window
    // sees = 1 (root) + tail.
    const size_t total_passes =
        effect_passes_.empty() ? 1 : effect_passes_.size();
    const bool need_fbos = total_passes > 1;
    const int32_t fbo_w = caps_width_  > 0 ? caps_width_  : surface_w_;
    const int32_t fbo_h = caps_height_ > 0 ? caps_height_ : surface_h_;
    if (need_fbos) resize_fbo_chain_(fbo_w, fbo_h);

    glBindBuffer(GL_ARRAY_BUFFER, quad_vbo_);
    float identity[16]; identity_matrix(identity);

    auto draw_pass = [&](const EffectPass& p, uint32_t in_tex, const float* xform) {
        glUseProgram(p.program);
        glEnableVertexAttribArray(p.a_pos);
        glEnableVertexAttribArray(p.a_uv);
        glVertexAttribPointer(p.a_pos, 2, GL_FLOAT, GL_FALSE,
                              sizeof(float) * 4, (void*)(uintptr_t)0);
        glVertexAttribPointer(p.a_uv,  2, GL_FLOAT, GL_FALSE,
                              sizeof(float) * 4, (void*)(uintptr_t)(sizeof(float) * 2));
        glActiveTexture(GL_TEXTURE0);
        if (p.is_oes) {
            glBindTexture(GL_TEXTURE_EXTERNAL_OES, in_tex);
        } else {
            glBindTexture(GL_TEXTURE_2D, in_tex);
        }
        if (p.u_tex >= 0)   glUniform1i(p.u_tex, 0);
        if (p.u_xform >= 0) glUniformMatrix4fv(p.u_xform, 1, GL_FALSE, xform);
        // Per-instance Effect Definition param uniforms (issue 0019 /
        // ADR-0012). Negative locations are silently ignored by gl_set_uniform.
        for (const auto& bp : p.bound_params) {
            gl_set_uniform(bp.location, bp.value);
        }
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisableVertexAttribArray(p.a_pos);
        glDisableVertexAttribArray(p.a_uv);
    };

    // Bind the window and set an aspect-preserving viewport. The quad is full
    // NDC (-1..1) and the UVs cover the whole frame, so a viewport that matches
    // the video aspect inside the surface yields letterbox/pillarbox bars rather
    // than stretching. The surface is cleared to black first so the bars are clean.
    auto bind_window_viewport = [&]() {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        // Re-query the LIVE window size every present. surface_w_/surface_h_ were
        // cached once at EGL surface creation, but the host SurfaceView (and its
        // EGL window buffer) can resize afterwards — e.g. a tool panel opens or
        // closes and the preview pane grows/shrinks — WITHOUT recreating the
        // editor. A stale size here sets the viewport for the old dimensions and,
        // because GL's origin is bottom-left, strands the picture in the
        // bottom-left corner of the resized buffer. Querying keeps the viewport
        // matched to the actual buffer.
        if (egl_display_ != EGL_NO_DISPLAY && egl_surface_ != EGL_NO_SURFACE) {
            EGLint live_w = 0, live_h = 0;
            if (eglQuerySurface(egl_display_, egl_surface_, EGL_WIDTH,  &live_w) &&
                eglQuerySurface(egl_display_, egl_surface_, EGL_HEIGHT, &live_h) &&
                live_w > 0 && live_h > 0) {
                surface_w_ = live_w;
                surface_h_ = live_h;
            }
        }
        // Clear the whole surface first so aspect-fit bars are clean black.
        glViewport(0, 0, surface_w_, surface_h_);
        glClearColor(0.f, 0.f, 0.f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        const FitRect r = aspect_fit(vid_w, vid_h, surface_w_, surface_h_);
        glViewport(r.x, r.y, r.w, r.h);
    };

    int ping = 0;
    if (total_passes == 1) {
        // Root only (no effects) → straight to the window.
        bind_window_viewport();
        draw_pass(root, input_tex, root_xform);
    } else {
        // Root → FBO[0].
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_[ping]);
        glViewport(0, 0, fbo_w, fbo_h);
        draw_pass(root, input_tex, root_xform);

        // Middle tail passes — ping-pong between fbo_[0] and fbo_[1].
        for (size_t i = 1; i + 1 < effect_passes_.size(); ++i) {
            int pong = ping ^ 1;
            glBindFramebuffer(GL_FRAMEBUFFER, fbo_[pong]);
            glViewport(0, 0, fbo_w, fbo_h);
            draw_pass(effect_passes_[i], fbo_tex_[ping], identity);
            ping = pong;
        }

        // Final tail pass → window.
        bind_window_viewport();
        draw_pass(effect_passes_.back(), fbo_tex_[ping], identity);
    }

    glBindBuffer(GL_ARRAY_BUFFER, 0);
    GLenum err = glGetError();
    if (err != GL_NO_ERROR) {
        AVF_WARN(TAG, "GL error after draw: 0x%x", err);
    }
    return true;
}

bool AndroidGLVideoSink::draw_one_frame_(const float oes_xform_4x4[16]) {
    // Live decode path: the OES root is always effect_passes_[0].
    if (effect_passes_.empty()) return false;
    return draw_chain_(effect_passes_[0], oes_texture_, oes_xform_4x4,
                       caps_width_, caps_height_);
}

bool AndroidGLVideoSink::draw_external_2d_(uint32_t texture) {
    // External-2D (VideoTrackSource/scrub) path: sampler2D root + shared effect
    // tail, so a clip's effects render here exactly as on the live path.
    // The VideoTrackSource already baked the SurfaceTexture transform into its 2D
    // texture, so the root xform is identity.
    static const float kIdentity[16] = {
        1.f, 0.f, 0.f, 0.f,  0.f, 1.f, 0.f, 0.f,
        0.f, 0.f, 1.f, 0.f,  0.f, 0.f, 0.f, 1.f,
    };
    return draw_chain_(present2d_root_, texture, kIdentity,
                       scrub_w_.load(std::memory_order_acquire),
                       scrub_h_.load(std::memory_order_acquire));
}

bool AndroidGLVideoSink::maybe_present_scrub_() {
    // Detached (surface destroyed under us): there is no window to swap to. Leave
    // scrub_pending_ untouched so the present is re-issued once a rebind restores
    // the EGL surface (apply_rebind_ also re-arms it).
    if (egl_surface_ == EGL_NO_SURFACE) return false;
    if (!scrub_pending_.exchange(false, std::memory_order_acq_rel)) return false;
    // Gap present: clear the window to opaque black and swap (issue 0012).
    if (scrub_black_.exchange(false, std::memory_order_acq_rel)) {
        set_render_stage_(RenderStage::Draw);
        glClearColor(0.f, 0.f, 0.f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        set_render_stage_(RenderStage::Swap);
        eglSwapBuffers(egl_display_, egl_surface_);
        set_render_stage_(RenderStage::Idle);
        external_presented_.fetch_add(1, std::memory_order_release);
        AVF_INFO(TAG, "scrub present: black (gap)");
        return true;
    }
    const uint32_t t = scrub_tex_.load(std::memory_order_acquire);
    if (!t) return false;
    set_render_stage_(RenderStage::Draw);
    // Publish the texture we are about to sample so the Compositor's ring
    // reuse skips this slot for the duration of the blit (prevents the
    // compositor lapping us and clearing the texture mid-draw → black flash).
    presenting_tex_.store(t, std::memory_order_release);
    const bool drew = draw_external_2d_(t);
    GLenum gl_err = glGetError();
    if (drew) {
        set_render_stage_(RenderStage::Swap);
        eglSwapBuffers(egl_display_, egl_surface_);
        external_presented_.fetch_add(1, std::memory_order_release);
    }
    // Blit + swap done: release the slot so the compositor can reuse it.
    presenting_tex_.store(0, std::memory_order_release);
    set_render_stage_(RenderStage::Idle);
    AVF_INFO(TAG, "scrub present: tex=%u %dx%d drew=%d gl_err=0x%x", t,
             scrub_w_.load(), scrub_h_.load(), drew ? 1 : 0, gl_err);
    return true;
}

void AndroidGLVideoSink::present_external_2d(uint32_t texture, int32_t width,
                                             int32_t height) noexcept {
    scrub_tex_.store(texture, std::memory_order_release);
    scrub_w_.store(width,  std::memory_order_release);
    scrub_h_.store(height, std::memory_order_release);
    scrub_pending_.store(true, std::memory_order_release);
    // Wake whichever render loop is parked (push: q_cv_; pull: flush_cv_).
    { std::lock_guard<std::mutex> lk(q_mu_);    q_cv_.notify_one(); }
    { std::lock_guard<std::mutex> lk(flush_mu_); flush_cv_.notify_all(); }
    AVF_INFO(TAG, "present_external_2d req: tex=%u %dx%d flushing=%d", texture,
             width, height, flushing_.load(std::memory_order_acquire) ? 1 : 0);
}

void AndroidGLVideoSink::present_black() noexcept {
    scrub_black_.store(true, std::memory_order_release);
    scrub_pending_.store(true, std::memory_order_release);
    { std::lock_guard<std::mutex> lk(q_mu_);    q_cv_.notify_one(); }
    { std::lock_guard<std::mutex> lk(flush_mu_); flush_cv_.notify_all(); }
}

void AndroidGLVideoSink::rebind_display_surface(NativeWindowHandle window) noexcept {
    { std::lock_guard<std::mutex> lk(rebind_mu_); rebind_window_ = window; }
    rebind_pending_.store(true, std::memory_order_release);
    // Wake whichever render loop is parked (push: q_cv_; pull: flush_cv_) so the
    // swap happens promptly even while paused/idle, not on the 1s heartbeat.
    { std::lock_guard<std::mutex> lk(q_mu_);    q_cv_.notify_one(); }
    { std::lock_guard<std::mutex> lk(flush_mu_); flush_cv_.notify_all(); }
    AVF_INFO(TAG, "rebind_display_surface req: win=%p", (void*)window);
}

void AndroidGLVideoSink::apply_rebind_() {
    if (egl_display_ == EGL_NO_DISPLAY) return;  // render thread not up yet

    NativeWindowHandle win = nullptr;
    { std::lock_guard<std::mutex> lk(rebind_mu_); win = rebind_window_; }

    // Release the context from the thread (fully current-less, so we don't
    // depend on EGL_KHR_surfaceless_context) and destroy the old window surface.
    // The old ANativeWindow is very likely already dead (Android destroyed the
    // SurfaceView), so do NOT touch it beyond eglDestroySurface.
    eglMakeCurrent(egl_display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (egl_surface_ != EGL_NO_SURFACE) {
        eglDestroySurface(egl_display_, egl_surface_);
        egl_surface_ = EGL_NO_SURFACE;
    }
    display_window_ = win;
    if (!win) {
        // Detach only — stay surfaceless (the swap sites skip while
        // egl_surface_ == EGL_NO_SURFACE) until the next rebind hands us a window.
        AVF_INFO(TAG, "rebind: detached (no window)");
        return;
    }

    // Attach with a few short retries: right after a Surface (re)appears the
    // BufferQueue can momentarily reject eglCreateWindowSurface / eglMakeCurrent.
    // A permanent bail would leave the sink detached forever (black preview until
    // the host happens to re-send a Surface). Bounded (≤ ~32ms on this rare path)
    // so a genuinely dead window can never spin the render thread; if all tries
    // fail we stay surfaceless and recover on the next rebind_display_surface.
    constexpr int kRebindTries = 3;
    for (int attempt = 0; attempt < kRebindTries; ++attempt) {
        egl_surface_ = eglCreateWindowSurface(
            egl_display_, egl_config_, static_cast<ANativeWindow*>(win), nullptr);
        if (egl_surface_ != EGL_NO_SURFACE &&
            eglMakeCurrent(egl_display_, egl_surface_, egl_surface_, egl_context_)) {
            break;  // attached
        }
        AVF_ERROR(TAG, "rebind: attach attempt %d/%d failed: 0x%x", attempt + 1,
                  kRebindTries, eglGetError());
        if (egl_surface_ != EGL_NO_SURFACE) {
            eglDestroySurface(egl_display_, egl_surface_);
            egl_surface_ = EGL_NO_SURFACE;
        }
        if (attempt + 1 < kRebindTries)
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    if (egl_surface_ == EGL_NO_SURFACE) {
        AVF_ERROR(TAG, "rebind: attach failed after %d tries; staying detached "
                       "until next rebind", kRebindTries);
        return;
    }
    eglQuerySurface(egl_display_, egl_surface_, EGL_WIDTH,  &surface_w_);
    eglQuerySurface(egl_display_, egl_surface_, EGL_HEIGHT, &surface_h_);
    AVF_INFO(TAG, "rebind: new surface %dx%d", surface_w_, surface_h_);

    // Re-present the last frame so the picture returns immediately while paused
    // (the common picker/background return). The last external-2D (Compositor /
    // scrub) texture is still valid — the rebind kept the shared GL context and
    // every texture; only the window surface changed. If nothing was ever
    // presented, clear to black rather than show undefined window content.
    if (scrub_tex_.load(std::memory_order_acquire) != 0) {
        scrub_pending_.store(true, std::memory_order_release);
    } else {
        present_black();
    }
}

bool AndroidGLVideoSink::wait_for_new_frame_locked_() {
    // ASurfaceTexture_updateTexImage returns 0 on success, negative
    // POSIX-ish error code otherwise. Per NDK docs.
    int st = ASurfaceTexture_updateTexImage(surface_texture_);
    if (st != 0) {
        AVF_WARN(TAG, "updateTexImage failed: %d", st);
        return false;
    }
    int64_t ts = ASurfaceTexture_getTimestamp(surface_texture_);
    if (ts > last_st_timestamp_ns_) {
        last_st_timestamp_ns_ = ts;
        return true;
    }
    // Spin until the timestamp advances. Budget bounds the worst-case
    // wait so a missed frame doesn't stall the whole render loop.
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::nanoseconds(kFrameAcquireBudgetNs);
    uint64_t spins = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
        st = ASurfaceTexture_updateTexImage(surface_texture_);
        if (st != 0) continue;
        ts = ASurfaceTexture_getTimestamp(surface_texture_);
        if (ts > last_st_timestamp_ns_) {
            last_st_timestamp_ns_ = ts;
            frame_acquire_spins_.fetch_add(spins + 1, std::memory_order_relaxed);
            return true;
        }
        ++spins;
    }
    frame_acquire_misses_.fetch_add(1, std::memory_order_relaxed);
    return false;
}

// ---------------------------------------------------------------------------
// Render thread loop
// ---------------------------------------------------------------------------
void AndroidGLVideoSink::render_thread_main() {
    using clk_t = std::chrono::steady_clock;

    // Heartbeat: fires every kHeartbeatPeriodMs of wall time regardless of
    // whether new frames are arriving. Without this, throttled per-frame
    // logs leave us blind to "still alive but rendering nothing" stalls.
    constexpr int64_t kHeartbeatPeriodMs = 1000;
    auto last_heartbeat = clk_t::now();
    auto last_progress  = clk_t::now();
    uint64_t last_rendered_seen = 0;

    auto emit_heartbeat = [&](const char* tag, size_t q_size) {
        const auto now_w = clk_t::now();
        const int64_t now_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                now_w.time_since_epoch()).count();
        const int64_t chain_w  = last_chain_wall_ns_.load(std::memory_order_acquire);
        const int64_t swap_w   = last_swap_wall_ns_.load(std::memory_order_acquire);
        const int64_t since_chain_ms = chain_w  ? (now_ns - chain_w)  / 1'000'000 : -1;
        const int64_t since_swap_ms  = swap_w   ? (now_ns - swap_w)   / 1'000'000 : -1;
        const int64_t since_progress_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            now_w - last_progress).count();
        AVF_INFO(TAG,
                 "heartbeat(%s): state=%s flushing=%d preroll_done=%d "
                 "rendered=%llu ext_presented=%llu dropped=%llu late_drops=%llu "
                 "spins=%llu misses=%llu chain_calls=%llu long_pace=%llu "
                 "long_enq=%llu long_swap=%llu "
                 "q.size=%zu since_chain_ms=%lld since_swap_ms=%lld "
                 "since_progress_ms=%lld last_st_ts_ns=%lld",
                 tag,
                 to_string(current_state()),
                 (int)flushing_.load(std::memory_order_acquire),
                 (int)first_preroll_done_.load(std::memory_order_acquire),
                 (unsigned long long)frames_rendered_.load(std::memory_order_acquire),
                 (unsigned long long)external_presented_.load(std::memory_order_acquire),
                 (unsigned long long)frames_dropped_.load(std::memory_order_acquire),
                 (unsigned long long)late_drops_.load(std::memory_order_relaxed),
                 (unsigned long long)frame_acquire_spins_.load(std::memory_order_relaxed),
                 (unsigned long long)frame_acquire_misses_.load(std::memory_order_relaxed),
                 (unsigned long long)chain_calls_.load(std::memory_order_relaxed),
                 (unsigned long long)long_pace_waits_.load(std::memory_order_relaxed),
                 (unsigned long long)long_enqueue_waits_.load(std::memory_order_relaxed),
                 (unsigned long long)long_swap_waits_.load(std::memory_order_relaxed),
                 q_size,
                 (long long)since_chain_ms,
                 (long long)since_swap_ms,
                 (long long)since_progress_ms,
                 (long long)last_st_timestamp_ns_);
    };

    for (;;) {
        PendingFrame frame;
        bool got_frame = false;
        {
            std::unique_lock<std::mutex> lk(q_mu_);
            set_render_stage_(RenderStage::Idle);
            // Timed wait so we can emit a heartbeat even if nothing arrives.
            q_cv_.wait_for(lk, std::chrono::milliseconds(kHeartbeatPeriodMs),
                           [this] {
                               return q_stop_ || !q_.empty() ||
                                      scrub_pending_.load(std::memory_order_acquire) ||
                                      rebind_pending_.load(std::memory_order_acquire);
                           });
            const auto now = clk_t::now();
            if (now - last_heartbeat >=
                std::chrono::milliseconds(kHeartbeatPeriodMs)) {
                emit_heartbeat(q_.empty() ? "idle" : "busy", q_.size());
                last_heartbeat = now;
                // Track whether frames_rendered is advancing wall-clock-wise
                // even when we DO have frames in the queue (== render thread
                // making progress).
                const uint64_t r_now =
                    frames_rendered_.load(std::memory_order_acquire);
                if (r_now != last_rendered_seen) {
                    last_rendered_seen = r_now;
                    last_progress      = now;
                }
            }
            if (q_stop_ && q_.empty()) break;
            // Do NOT `continue` on an empty queue here: an empty-queue wakeup is
            // exactly how an external-2D present arrives in the lean preview
            // graph (no push frame ever enters q_, only scrub_pending_ is set).
            // Falling through lets maybe_present_scrub_() below (outside the
            // lock) service it; got_frame stays false so a pure heartbeat
            // wakeup with nothing pending is harmlessly skipped by !got_frame.
            if (!q_.empty()) {
                frame = std::move(q_.front());
                q_.pop_front();
                got_frame = true;
            }
        }
        // Free slot for any chain_fn currently blocked in enqueue_frame().
        q_cv_.notify_one();

        // Live surface rebind (background/foreground, picker round-trip): swap
        // the EGL window surface in place BEFORE any present so we never draw to
        // a dead window.
        if (rebind_pending_.exchange(false, std::memory_order_acq_rel)) apply_rebind_();

        // Scrub present (no-op unless a request is pending).
        if (maybe_present_scrub_()) continue;

        if (!got_frame) continue;
        process_pending_frame_(frame);
    }

    teardown_egl_and_gl_();
    AVF_INFO(TAG, "render thread exit");
}

// ---------------------------------------------------------------------------
// Shared per-frame processing — release slot → acquire → draw → pace → swap →
// async-done. Called by BOTH render loops. The "release the codec slot BEFORE
// pacing" ordering (step 1 before step 4) is the invariant that prevents the
// AMediaCodec_releaseOutputBuffer deadlock; keep it in one place.
// ---------------------------------------------------------------------------
void AndroidGLVideoSink::process_pending_frame_(PendingFrame& frame) {
    using clk_t = std::chrono::steady_clock;

    // Advance the frame counter the watchdog reports against.
    render_stage_frame_.fetch_add(1, std::memory_order_relaxed);

    if (flushing_.load(std::memory_order_acquire)) {
        if (frame.buffer) {
            if (auto* m = find_meta<AndroidVideoFrameMeta>(frame.buffer)) {
                m->release_now(/*render=*/false);
            }
        }
        return;
    }

    // Detached (surface destroyed under us, e.g. backgrounded): there is no
    // window to present to and the render thread's context is current-less.
    // DROP the frame (release the codec slot WITHOUT queueing into a
    // SurfaceTexture we are not draining — that would fill the BufferQueue and
    // block this thread) and return. Touches no GL, so it is safe with no
    // current context. The picture is restored by the next rebind, which
    // re-presents the last composited frame.
    if (egl_surface_ == EGL_NO_SURFACE) {
        if (frame.buffer) {
            if (auto* m = find_meta<AndroidVideoFrameMeta>(frame.buffer)) {
                m->release_now(/*render=*/false);
            }
        }
        return;
    }

    // 1. Release codec slot FIRST — frame now lives in the SurfaceTexture
    //    BufferQueue (synchronous: queueBuffer completes inline). This MUST
    //    happen before any pacing wait (step 4): once the slot is returned
    //    the codec pool can refill, so we never hold a decode buffer while
    //    sleeping. That invariant is what prevents the releaseOutputBuffer
    //    deadlock.
    set_render_stage_(RenderStage::ReleaseSlot);
    auto* meta = find_meta<AndroidVideoFrameMeta>(frame.buffer);
    if (meta) meta->release_now(/*render=*/true);

    // 2. Pull the new frame into the OES texture (with verification).
    set_render_stage_(RenderStage::AcquireFrame);
    const auto wait_frame_start = clk_t::now();
    bool have_frame = wait_for_new_frame_locked_();
    const int64_t wait_frame_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        clk_t::now() - wait_frame_start).count();
    if (!have_frame) {
        // No new frame arrived in time — skip this swap. Counts as a
        // drop for QoS purposes (stat already incremented in
        // wait_for_new_frame_locked_).
        frames_dropped_.fetch_add(1, std::memory_order_release);
        AVF_WARN(TAG,
                 "render thread: wait_for_new_frame missed after %lldms "
                 "(misses=%llu)",
                 (long long)wait_frame_ms,
                 (unsigned long long)frame_acquire_misses_.load(
                     std::memory_order_relaxed));
        return;
    }
    if (wait_frame_ms > 5) {
        AVF_WARN(TAG, "render thread: slow updateTexImage = %lldms",
                 (long long)wait_frame_ms);
    }

    // 3. Get SurfaceTexture transform matrix and draw.
    set_render_stage_(RenderStage::Draw);
    float xform[16];
    ASurfaceTexture_getTransformMatrix(surface_texture_, xform);
    draw_one_frame_(xform);

    // 4. Pace to wall_target — AFTER the codec slot was returned in step 1,
    //    so we are NOT holding any decode buffer while we wait. This is the
    //    only place playback is throttled now; FlushStart interrupts the
    //    wait promptly via flush_cv_. Drawing already happened, so the GPU
    //    can work on the frame in parallel; we only gate the swap.
    if (auto* clk = clock(); clk && frame.wall_target.is_valid()) {
        set_render_stage_(RenderStage::Pace);
        const auto pace_start = clk_t::now();
        for (;;) {
            const ClockTime now_t = clk->now();
            if (!now_t.is_valid() || now_t >= frame.wall_target) break;
            const int64_t wait_ns = (frame.wall_target - now_t).nanoseconds();
            std::unique_lock<std::mutex> lk(flush_mu_);
            if (flush_cv_.wait_for(
                    lk, std::chrono::nanoseconds(wait_ns),
                    [this] { return flushing_.load(std::memory_order_acquire); })) {
                break;  // flushing — stop pacing, present immediately
            }
        }
        const int64_t pace_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            clk_t::now() - pace_start).count();
        // ~33ms at 30fps is normal. Much longer means the clock/PLL pushed
        // wall_target into the future — a "preview looks stuck" suspect, but
        // NOT a deadlock since no slot is held here.
        if (pace_ms > 100) {
            const uint64_t lw =
                long_pace_waits_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (lw <= 5 || (lw % 30) == 0) {
                AVF_WARN(TAG,
                         "render thread: long pace wait #%llu = %lldms "
                         "(target ts=%lldms)",
                         (unsigned long long)lw, (long long)pace_ms,
                         (long long)frame.wall_target.milliseconds());
            }
        }
    }

    // 5. Present.
    set_render_stage_(RenderStage::Swap);
    const auto swap_start = clk_t::now();
    eglSwapBuffers(egl_display_, egl_surface_);
    const auto swap_end = clk_t::now();
    const int64_t swap_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        swap_end - swap_start).count();
    // 60Hz vsync = ~16ms; anything beyond ~50ms means the compositor
    // dropped us (app paused, window not visible, etc.) or the GPU
    // is genuinely stuck.
    if (swap_ms > 50) {
        const uint64_t ls = long_swap_waits_.fetch_add(
            1, std::memory_order_relaxed) + 1;
        if (ls <= 5 || (ls % 30) == 0) {
            AVF_WARN(TAG,
                     "render thread: long eglSwapBuffers #%llu = %lldms",
                     (unsigned long long)ls, (long long)swap_ms);
        }
    }
    last_swap_wall_ns_.store(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            swap_end.time_since_epoch()).count(),
        std::memory_order_release);

    const uint64_t r = frames_rendered_.fetch_add(1, std::memory_order_release) + 1;
    // Loosened throttle: at 30 fps this gives ~1 line per second, which
    // is dense enough to spot stalls without spamming.
    if (r <= 30 || (r % 30) == 0) {
        AVF_INFO(TAG, "rendered #%llu ts=%lld swap_ms=%lld",
                 (unsigned long long)r,
                 (long long)last_st_timestamp_ns_,
                 (long long)swap_ms);
    }
    if (frame.wall_target.is_valid()) {
        last_render_ns_.store(frame.wall_target.nanoseconds(),
                              std::memory_order_release);
    }

    // 6. AsyncDone bookkeeping (preroll / post-seek). Mirrors
    //    AndroidVideoSink so Player/Editor's seek-complete logic works.
    if (frame.is_preroll) {
        first_preroll_done_.store(true, std::memory_order_release);
    }
    if (pending_async_done_.exchange(false, std::memory_order_acq_rel)) {
        const uint32_t seq = frame.is_preroll
            ? frame.flush_seqnum
            : last_flush_seqnum_.load(std::memory_order_acquire);
        post_message(Message::make_async_done(this, seq));
        AVF_INFO(TAG, "async_done seq=%u (preroll=%d)",
                 seq, frame.is_preroll ? 1 : 0);
    }
}

// ---------------------------------------------------------------------------
// Pull-mode helpers
// ---------------------------------------------------------------------------

bool AndroidGLVideoSink::build_render_frame_(const BufferPtr& buffer,
                                             PendingFrame& out) {
    // Mirrors render()'s pacing decision, minus the enqueue. Kept separate so
    // the proven push render() stays byte-for-byte unchanged.
    auto* clk = clock();
    ClockTime base_time_local;
    Segment   segment_local;
    {
        std::lock_guard<std::mutex> lk(pos_mu_);
        base_time_local = base_time_;
        segment_local   = segment_;
    }
    const ClockTime running = segment_running_time(segment_local, buffer->pts);
    if (!clk || !running.is_valid()) {
        out.buffer      = buffer;
        out.wall_target = ClockTime(0);  // render ASAP
        return true;
    }
    if (need_rebase_.exchange(false, std::memory_order_acq_rel) ||
        !base_time_local.is_valid()) {
        const ClockTime now_rebase = clk->now();
        base_time_local            = now_rebase - running;
        {
            std::lock_guard<std::mutex> lk(pos_mu_);
            base_time_ = base_time_local;
        }
        rebase_time_ns_.store(now_rebase.nanoseconds(), std::memory_order_release);
        pll_initialised_ = false;
    }
    base_time_local = apply_audio_pll_(base_time_local, running);

    const ClockTime wall_target = base_time_local + running;
    const ClockTime now_t       = clk->now();
    const int64_t   late_us     = (now_t - wall_target).microseconds();
    const int64_t   rebase_ns   = rebase_time_ns_.load(std::memory_order_acquire);
    const bool      in_grace    = rebase_ns != 0 &&
                                  (now_t.nanoseconds() - rebase_ns) < kRebaseGraceNs;
    if (late_us > kDropLateUs && !in_grace) {
        if (auto* meta = find_meta<AndroidVideoFrameMeta>(buffer)) {
            meta->release_now(/*render=*/false);
        }
        const uint64_t fd = frames_dropped_.fetch_add(1, std::memory_order_release) + 1;
        const uint64_t ld = late_drops_.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ld <= 5 || (ld % 30) == 0) {
            AVF_WARN(TAG,
                     "pull: late-drop ld#%llu (total dropped=%llu) pts=%lldms "
                     "late=%lldms",
                     (unsigned long long)ld, (unsigned long long)fd,
                     (long long)(buffer->pts.is_valid()
                                     ? buffer->pts.milliseconds() : -1),
                     (long long)(late_us / 1000));
        }
        return false;
    }
    out.buffer      = buffer;
    out.wall_target = wall_target;
    return true;
}

// Pull render loop: the EGL thread drains the upstream queue directly via
// Pad::pull (no internal q_, no upstream drain Task). Events still arrive via
// on_event (the queue forwards them through send_event), so caps/segment/
// flush/EOS handling is identical to push — only buffers come through pull.
void AndroidGLVideoSink::render_thread_main_pull_() {
    using clk_t = std::chrono::steady_clock;
    constexpr int64_t kHeartbeatPeriodMs = 1000;
    auto last_heartbeat = clk_t::now();

    for (;;) {
        set_render_stage_(RenderStage::Idle);

        {
            std::lock_guard<std::mutex> lk(q_mu_);
            if (q_stop_) break;
        }
        // Live surface rebind (background/foreground, picker round-trip): swap
        // the EGL window surface in place before any present.
        if (rebind_pending_.exchange(false, std::memory_order_acq_rel)) apply_rebind_();
        // Scrub present (no-op unless a request is pending). This is how scrub
        // frames reach the display while preview is suspended (flushing): the
        // editor flushes the preview graph so this loop parks below instead of
        // blocking inside pull(), then present requests are serviced here.
        if (maybe_present_scrub_()) continue;
        // Park while flushing (FlushStart set flushing_ via on_event); resume
        // on FlushStop, a scrub request, or teardown.
        if (flushing_.load(std::memory_order_acquire)) {
            std::unique_lock<std::mutex> lk(flush_mu_);
            flush_cv_.wait_for(
                lk, std::chrono::milliseconds(kHeartbeatPeriodMs),
                [this] {
                    return !flushing_.load(std::memory_order_acquire) ||
                           scrub_pending_.load(std::memory_order_acquire) ||
                           rebind_pending_.load(std::memory_order_acquire);
                });
            continue;
        }

        // Park while PAUSED after the first frame has been surfaced. Pulling
        // any further in PAUSED would either (a) drop frames that should be
        // buffered in q-v-render for the eventual PLAYING transition, which
        // is what caused the historical A/V offset that player.cc patches
        // with a seek(0) on first play(), or (b) try to render with a clock
        // that isn't advancing and wedge on pacing. Wake on PLAYING request,
        // flush, scrub or the heartbeat timeout (for teardown via q_stop_).
        if (first_preroll_done_.load(std::memory_order_acquire) &&
            !playing_requested_.load(std::memory_order_acquire)) {
            std::unique_lock<std::mutex> lk(flush_mu_);
            flush_cv_.wait_for(
                lk, std::chrono::milliseconds(kHeartbeatPeriodMs),
                [this] {
                    return playing_requested_.load(std::memory_order_acquire) ||
                           flushing_.load(std::memory_order_acquire) ||
                           scrub_pending_.load(std::memory_order_acquire) ||
                           rebind_pending_.load(std::memory_order_acquire);
                });
            continue;
        }

        BufferPtr buf;
        const FlowReturn rc = sink_pad_->pull(buf);

        const auto now_w = clk_t::now();
        if (now_w - last_heartbeat >= std::chrono::milliseconds(kHeartbeatPeriodMs)) {
            AVF_INFO(TAG,
                     "pull heartbeat: rc=%d rendered=%llu dropped=%llu flushing=%d",
                     (int)rc,
                     (unsigned long long)frames_rendered_.load(std::memory_order_acquire),
                     (unsigned long long)frames_dropped_.load(std::memory_order_acquire),
                     (int)flushing_.load(std::memory_order_acquire));
            last_heartbeat = now_w;
        }

        if (rc == FlowReturn::Flushing) {
            // Teardown or mid-stream flush. Brief bounded wait avoids a busy
            // spin during the window where the upstream queue has stopped but
            // our own q_stop_ hasn't been set yet (upstream-first state-down).
            std::unique_lock<std::mutex> lk(flush_mu_);
            flush_cv_.wait_for(lk, std::chrono::milliseconds(5),
                               [this] { return flushing_.load(std::memory_order_acquire); });
            continue;
        }
        if (rc == FlowReturn::Eos) {
            // EOS already delivered to on_event by the queue (tail-grace wait +
            // Message::Eos posted there). Nothing to render; idle until torn
            // down — the next pull blocks on the now-empty queue.
            continue;
        }
        if (rc != FlowReturn::Ok || !buf) continue;

        // Use playing_requested_ rather than current_state(): the PAUSED park
        // gate above keys off the same flag, and we must agree with it. (Also
        // sidesteps the brief window where pull() returns after PLAYING was
        // requested but Element::state_ hasn't been stored yet.)
        const bool playing =
            playing_requested_.load(std::memory_order_acquire);
        PendingFrame frame;
        if (!first_preroll_done_.load(std::memory_order_acquire)) {
            // First frame: surface it immediately as the preview (preroll).
            frame.buffer       = buf;
            frame.wall_target  = ClockTime(0);
            frame.is_preroll   = true;
            frame.flush_seqnum = last_flush_seqnum_.load(std::memory_order_acquire);
        } else if (!playing) {
            // Rare: PLAYING was rescinded (PLAYING->PAUSED) between exiting
            // the park and pull() returning. Return the slot without
            // rendering and let the next loop iteration re-park.
            if (auto* m = find_meta<AndroidVideoFrameMeta>(buf)) {
                m->release_now(/*render=*/false);
            }
            continue;
        } else if (!build_render_frame_(buf, frame)) {
            continue;  // late-dropped (slot released inside)
        }
        process_pending_frame_(frame);
    }

    teardown_egl_and_gl_();
    AVF_INFO(TAG, "pull render thread exit");
}

// ---------------------------------------------------------------------------
// Watchdog thread — names the render-loop step that hangs
// ---------------------------------------------------------------------------
void AndroidGLVideoSink::watchdog_main() {
    using clk_t = std::chrono::steady_clock;

    auto stage_name = [](int s) -> const char* {
        switch (static_cast<RenderStage>(s)) {
            case RenderStage::Idle:         return "Idle";
            case RenderStage::ReleaseSlot:  return "ReleaseSlot(releaseOutputBuffer)";
            case RenderStage::AcquireFrame: return "AcquireFrame(updateTexImage)";
            case RenderStage::Draw:         return "Draw";
            case RenderStage::Pace:         return "Pace(wall_target wait)";
            case RenderStage::Swap:         return "Swap(eglSwapBuffers)";
        }
        return "?";
    };

    // A non-Idle stage stuck longer than this is a hang. One frame at 30fps
    // is ~33ms; releaseOutputBuffer/draw/swap should each be a few ms. 300ms
    // is well past any legitimate per-step time.
    constexpr int64_t kStuckThresholdMs = 300;
    // Throttle repeats so a long hang doesn't flood the log, but still
    // re-confirms every second that we're still stuck.
    int64_t last_warned_ts_ns = 0;

    while (!watchdog_stop_.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));

        const int     stage    = render_stage_.load(std::memory_order_acquire);
        const int64_t stage_ts = render_stage_ts_ns_.load(std::memory_order_acquire);
        // Idle (waiting for a frame) and Pace (sleeping to wall_target with the
        // codec slot ALREADY returned) are legitimate waits that hold no decode
        // buffer — they can outlast kStuckThresholdMs without being a hang.
        if (static_cast<RenderStage>(stage) == RenderStage::Idle ||
            static_cast<RenderStage>(stage) == RenderStage::Pace) continue;
        if (stage_ts == 0) continue;

        const int64_t now_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                clk_t::now().time_since_epoch()).count();
        const int64_t stuck_ms = (now_ns - stage_ts) / 1'000'000;
        if (stuck_ms < kStuckThresholdMs) continue;

        // Re-warn at most ~1/sec while the same hang persists.
        if (last_warned_ts_ns != 0 &&
            now_ns - last_warned_ts_ns < 1'000'000'000) {
            continue;
        }
        last_warned_ts_ns = now_ns;

        AVF_WARN(TAG,
                 "WATCHDOG: render thread stuck in stage '%s' for %lldms "
                 "(frame #%llu). Pipeline back-pressure will stall demux + "
                 "audio. Likely a blocking GL/codec call (surface lost?).",
                 stage_name(stage), (long long)stuck_ms,
                 (unsigned long long)render_stage_frame_.load(
                     std::memory_order_relaxed));
    }
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
