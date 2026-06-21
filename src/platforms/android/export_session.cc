#include "avf/platforms/android/export_session.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "avf/core/aspect_fit.h"
#include "avf/core/audio_time.h"
#include "avf/core/buffer.h"
#include "avf/core/error.h"
#include "avf/core/logger.h"
#include "avf/core/memory.h"
#include "avf/core/pad.h"
#include "avf/platforms/android/android_audio_encoder.h"
#include "avf/platforms/android/android_video_encoder.h"
#include "avf/platforms/android/audio_track_source.h"   // AudioBlock, kAudio*
#include "avf/platforms/android/compositor.h"
#include "avf/platforms/android/gl_util.h"
#include "avf/platforms/android/mixer.h"
#include "avf/platforms/android/video_track_source.h"  // CachedFrame
#include "avf/platforms/ffmpeg/ffmpeg_mux_sink.h"

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::android::ExportSession";

// Same passthrough sampler2D program the GL video sink uses for the scrub
// present path, so a composited frame blits onto the encoder Surface with the
// identical orientation/UV convention as preview (identity u_xform).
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

constexpr const char* kFragPassthrough = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
void main() { frag = texture(u_tex, v_uv); }
)";

constexpr float kIdentity[16] = {
    1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

std::string venc_mime(const std::string& cfg_codec) {
    if (cfg_codec.find("hevc") != std::string::npos ||
        cfg_codec.find("h265") != std::string::npos ||
        cfg_codec.find("265") != std::string::npos) {
        return "video/hevc";
    }
    return "video/avc";
}
}  // namespace

struct ExportSession::Impl {
    ExportConfig             cfg;
    std::vector<TrackClip>   clips;
    std::vector<std::string> z_order;
    std::vector<EffectSpan>  effect_spans;  // timeline effects, mirror of preview
    std::vector<Transition>  transitions;   // boundary transitions, mirror of preview
    int                      proj_w = 0;  // Project Resolution (0 = default), ADR-0016
    int                      proj_h = 0;

    std::unique_ptr<Compositor>            comp;
    std::unique_ptr<Mixer>                 mixer;
    std::unique_ptr<AndroidVideoEncoder>   enc;
    std::unique_ptr<AndroidAudioEncoder>   aenc;
    std::unique_ptr<ffmpeg::FfmpegMuxSink> mux;

    // Audio worker plumbing. The audio lockstep loop runs on its own thread so
    // it can pull the Mixer (which BLOCKS in MediaCodec / swresample) without
    // stalling the video loop and the GL EGL_RECORDABLE_ANDROID swap chain.
    std::thread       audio_thread;
    std::atomic<bool> audio_done{false};       // EOS pushed to AAC encoder
    std::atomic<bool> audio_failed{false};     // worker bailed early

    // Master GL context (window-capable), shared with the Compositor. Created
    // by ExportSession (not GlHeadlessContext) because we need a config with
    // EGL_WINDOW_BIT to wrap the encoder's input Surface.
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLConfig  egl_cfg = nullptr;
    EGLSurface win = EGL_NO_SURFACE;

    GLuint prog = 0;
    GLint  u_tex = -1, u_xform = -1, a_pos = -1, a_uv = -1;
    GlQuad quad;

    PFNEGLPRESENTATIONTIMEANDROIDPROC present_time = nullptr;

    bool init_master_gl() {
        dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (dpy == EGL_NO_DISPLAY) return false;
        if (!eglInitialize(dpy, nullptr, nullptr)) return false;
        // EGL_RECORDABLE_ANDROID is mandatory when the EGLSurface wraps a
        // MediaCodec encoder input Surface: it tells the driver to allocate
        // buffers in a layout the video encoder can consume. Without it the
        // encoder reads uninitialised/black buffers and the whole export is
        // black (preview renders to an on-screen Surface, which needs no such
        // flag — hence preview is fine while export was all black).
        const EGLint cfg_attrs[] = {
            EGL_RENDERABLE_TYPE,     EGL_OPENGL_ES3_BIT,
            EGL_SURFACE_TYPE,        EGL_WINDOW_BIT,
            EGL_RED_SIZE,   8, EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE,  8, EGL_ALPHA_SIZE, 8,
            EGL_RECORDABLE_ANDROID,  1,
            EGL_NONE};
        EGLint n = 0;
        if (!eglChooseConfig(dpy, cfg_attrs, &egl_cfg, 1, &n) || n < 1) {
            return false;
        }
        const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        ctx = eglCreateContext(dpy, egl_cfg, EGL_NO_CONTEXT, ctx_attrs);
        if (ctx == EGL_NO_CONTEXT) return false;
        present_time = reinterpret_cast<PFNEGLPRESENTATIONTIMEANDROIDPROC>(
            eglGetProcAddress("eglPresentationTimeANDROID"));
        return true;
    }

    bool make_export_current() {
        return eglMakeCurrent(dpy, win, win, ctx) == EGL_TRUE;
    }

    bool build_program() {
        if (!make_export_current()) return false;
        prog = gl_build_program(kVertexShader, kFragPassthrough);
        if (!prog) return false;
        u_tex   = glGetUniformLocation(prog, "u_tex");
        u_xform = glGetUniformLocation(prog, "u_xform");
        a_pos   = glGetAttribLocation(prog, "a_pos");
        a_uv    = glGetAttribLocation(prog, "a_uv");
        return quad.init();
    }

    void render_frame(const CachedFrame& f, int64_t pts_ns) {
        make_export_current();
        // Clear the whole encoder surface first so aspect-fit bars are black.
        glViewport(0, 0, cfg.width, cfg.height);
        glClearColor(0.f, 0.f, 0.f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        if (!f.black && f.texture != 0) {
            // Fit the composited canvas into the (possibly differently-shaped)
            // export resolution without distorting it — same policy as preview.
            const FitRect r = aspect_fit(f.width, f.height, cfg.width, cfg.height);
            glViewport(r.x, r.y, r.w, r.h);
            glUseProgram(prog);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, f.texture);
            glUniform1i(u_tex, 0);
            glUniformMatrix4fv(u_xform, 1, GL_FALSE, kIdentity);
            quad.draw(a_pos, a_uv);
            glBindTexture(GL_TEXTURE_2D, 0);
            glViewport(0, 0, cfg.width, cfg.height);
        }
        if (present_time) present_time(dpy, win, pts_ns);
        eglSwapBuffers(dpy, win);
    }

    void teardown_gl() {
        if (dpy == EGL_NO_DISPLAY) return;
        // Delete GL objects while the context is current; only then unbind.
        if (ctx != EGL_NO_CONTEXT && win != EGL_NO_SURFACE) {
            eglMakeCurrent(dpy, win, win, ctx);
            if (prog) { glDeleteProgram(prog); prog = 0; }
            quad.teardown();
        }
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (win != EGL_NO_SURFACE) { eglDestroySurface(dpy, win); win = EGL_NO_SURFACE; }
        if (ctx != EGL_NO_CONTEXT) { eglDestroyContext(dpy, ctx); ctx = EGL_NO_CONTEXT; }
        // Do not eglTerminate the default display; it may be shared process-wide.
    }
};

ExportSession::ExportSession(ExportConfig cfg, std::vector<TrackClip> clips,
                             std::vector<std::string> z_order,
                             int proj_w, int proj_h)
    : impl_(std::make_unique<Impl>()) {
    impl_->cfg     = std::move(cfg);
    impl_->clips   = std::move(clips);
    impl_->z_order = std::move(z_order);
    impl_->proj_w  = proj_w;
    impl_->proj_h  = proj_h;
}

ExportSession::~ExportSession() {
    cancel_.store(true, std::memory_order_release);
    if (worker_.joinable()) worker_.join();
}

void ExportSession::set_effect_spans(std::vector<EffectSpan> spans) {
    impl_->effect_spans = std::move(spans);
}

void ExportSession::set_transitions(std::vector<Transition> transitions) {
    impl_->transitions = std::move(transitions);
}

Result<void> ExportSession::start() {
    if (running_.exchange(true, std::memory_order_acq_rel)) {
        return fail(ErrorCode::InvalidState, "export already running");
    }
    worker_ = std::thread([this] { run_(); });
    return ok();
}

namespace {

// f32 (Mixer canonical) → S16LE (AAC encoder input). Mixer already soft-limits
// the per-track sum into [-1, 1]; clamp here is a defensive belt against
// numeric corner cases (e.g. NaN). Allocates a Buffer ready for feed_pcm().
BufferPtr f32_block_to_s16_buffer(const AudioBlock& blk, ClockTime pts) {
    if (blk.frames <= 0) return nullptr;
    const size_t total_samples = static_cast<size_t>(blk.frames) * kAudioChannels;
    auto buf = Buffer::create_allocated(total_samples * sizeof(int16_t));
    if (!buf || buf->memory_count() == 0) return nullptr;
    MapInfo info{};
    if (!buf->memory_at(0)->map(MapMode::Write, &info) || !info.data) return nullptr;
    auto* dst = static_cast<int16_t*>(info.data);

    if (blk.silent || blk.samples.empty()) {
        std::memset(dst, 0, info.size);
    } else {
        const size_t n = std::min(total_samples, blk.samples.size());
        for (size_t i = 0; i < n; ++i) {
            float s = blk.samples[i];
            if (s != s) s = 0.0f;       // NaN guard
            if (s >  1.0f) s =  1.0f;
            if (s < -1.0f) s = -1.0f;
            dst[i] = static_cast<int16_t>(
                s >= 0.0f ? s * 32767.0f + 0.5f : s * 32768.0f - 0.5f);
        }
        // Pad any tail (shouldn't happen — Mixer fills frames exactly — but
        // be defensive against shorter samples vector).
        if (n < total_samples) {
            std::memset(dst + n, 0, (total_samples - n) * sizeof(int16_t));
        }
    }
    buf->memory_at(0)->unmap(&info);
    buf->pts = pts;
    return buf;
}

}  // namespace

void ExportSession::run_() {
    const ExportConfig& cfg = impl_->cfg;
    std::string err;
    bool ok_done = false;

    auto finish = [&](bool success, std::string message) {
        // Tear down in the reverse order of bring-up:
        //   audio worker (it pushed final EOS to AAC encoder)
        //   compositor (owns a GL context shared with ours)
        //   master GL (wraps the video encoder's input Surface)
        //   video encoder + audio encoder (release any held resources)
        //   muxer (writer thread joined by Null transition / dtor)
        if (impl_->audio_thread.joinable()) impl_->audio_thread.join();
        if (impl_->mixer) impl_->mixer->close();
        if (impl_->comp)  impl_->comp->close();
        impl_->teardown_gl();
        if (impl_->enc)   impl_->enc->change_state(State::Null);
        if (impl_->aenc)  impl_->aenc->change_state(State::Null);
        if (impl_->mux)   impl_->mux->change_state(State::Null);
        running_.store(false, std::memory_order_release);
        if (done_cb_) done_cb_(success, message);
    };

    // --- master GL context (window-capable, shared with the Compositor) ----
    if (!impl_->init_master_gl()) {
        finish(false, "export: master GL context init failed");
        return;
    }

    // --- video encoder (Surface input) -------------------------------------
    impl_->enc = std::make_unique<AndroidVideoEncoder>("export-venc");
    VideoEncoderConfig venc;
    venc.mime             = venc_mime(cfg.video_encoder);
    venc.width            = cfg.width;
    venc.height           = cfg.height;
    venc.bitrate_bps      = cfg.video_bitrate;
    venc.framerate        = cfg.framerate;
    venc.i_frame_interval = 2;
    impl_->enc->set_config(venc);
    impl_->enc->set_input_mode(VideoEncoderInputMode::Surface);

    // --- audio encoder (AAC, Buffer input, S16LE) --------------------------
    impl_->aenc = std::make_unique<AndroidAudioEncoder>("export-aenc");
    AudioEncoderConfig aenc_cfg;
    aenc_cfg.mime         = "audio/mp4a-latm";
    aenc_cfg.sample_rate  = kAudioRate;       // 48000
    aenc_cfg.channels     = kAudioChannels;   // 2
    aenc_cfg.bitrate_bps  = cfg.audio_bitrate > 0 ? cfg.audio_bitrate : 192'000;
    impl_->aenc->set_config(aenc_cfg);

    // --- muxer (multi-pad) -------------------------------------------------
    impl_->mux = std::make_unique<ffmpeg::FfmpegMuxSink>("export-mux");
    impl_->mux->set_output_url(cfg.output_url);
    impl_->mux->set_video_format(venc.mime, cfg.width, cfg.height, cfg.framerate);
    impl_->mux->set_audio_format("audio/mp4a-latm", kAudioRate, kAudioChannels);

    if (auto rc = Pad::link(impl_->enc->src_pad(), impl_->mux->video_sink_pad()); !rc) {
        finish(false, "export: video encoder -> muxer link failed");
        return;
    }
    if (auto rc = Pad::link(impl_->aenc->src_pad(), impl_->mux->audio_sink_pad()); !rc) {
        finish(false, "export: audio encoder -> muxer link failed");
        return;
    }

    // PAUSED creates + starts the codecs and exposes the video input Surface.
    // PLAYING wakes the muxer's writer thread.
    if (impl_->mux->change_state(State::Paused)  == StateChangeReturn::Failure ||
        impl_->mux->change_state(State::Playing) == StateChangeReturn::Failure) {
        finish(false, "export: muxer start failed");
        return;
    }
    if (impl_->enc->change_state(State::Paused)  == StateChangeReturn::Failure ||
        impl_->enc->change_state(State::Playing) == StateChangeReturn::Failure) {
        finish(false, "export: video encoder start failed");
        return;
    }
    if (impl_->aenc->change_state(State::Paused) == StateChangeReturn::Failure ||
        impl_->aenc->change_state(State::Playing) == StateChangeReturn::Failure) {
        finish(false, "export: audio encoder start failed");
        return;
    }

    NativeWindowHandle anw = impl_->enc->input_surface();
    if (!anw) {
        finish(false, "export: video encoder produced no input Surface");
        return;
    }
    impl_->win = eglCreateWindowSurface(
        impl_->dpy, impl_->egl_cfg,
        reinterpret_cast<EGLNativeWindowType>(anw), nullptr);
    if (impl_->win == EGL_NO_SURFACE) {
        finish(false, "export: eglCreateWindowSurface failed");
        return;
    }
    if (!impl_->build_program()) {
        finish(false, "export: GL program/quad build failed");
        return;
    }

    // --- dedicated Compositor (synchronous pull, NO start_pumps) -----------
    impl_->comp = std::make_unique<Compositor>("export-comp");
    impl_->comp->set_clips(impl_->clips);
    impl_->comp->set_track_order(impl_->z_order);
    impl_->comp->set_project_resolution(impl_->proj_w, impl_->proj_h);  // ADR-0016
    impl_->comp->set_effect_spans(impl_->effect_spans);  // mirror preview (issue 0017)
    impl_->comp->set_transitions(impl_->transitions);    // mirror preview (ADR-0029)
    impl_->comp->set_shared_egl_context(impl_->dpy, impl_->ctx, impl_->egl_cfg);
    if (auto rc = impl_->comp->open(); !rc) {
        finish(false, "export: compositor open failed: " + rc.error().message());
        return;
    }
    // Snapshot Transition boundary frames once, up front, so the export
    // advance_to loop only reads them (ADR-0029) — same model as preview.
    impl_->comp->prewarm_transitions();

    // --- dedicated Mixer (audio mirror of the Compositor) ------------------
    // It receives ALL clips — audio-less video clips contribute silent blocks,
    // exactly as in preview, so behaviour stays consistent with what the user
    // hears in the Mixer-driven preview.
    impl_->mixer = std::make_unique<Mixer>("export-mix");
    impl_->mixer->set_clips(impl_->clips);
    if (auto rc = impl_->mixer->open(); !rc) {
        finish(false, "export: mixer open failed: " + rc.error().message());
        return;
    }

    const ClockTime v_dur  = impl_->comp->duration();
    const ClockTime a_dur  = impl_->mixer->duration();
    const int64_t   dur_ns = std::max(
        v_dur.is_valid() ? v_dur.nanoseconds() : 0,
        a_dur.is_valid() ? a_dur.nanoseconds() : 0);
    const int       fps    = cfg.framerate > 0 ? cfg.framerate : 30;
    const int64_t   fdur   = 1'000'000'000LL / fps;
    if (dur_ns <= 0) {
        finish(false, "export: timeline has zero duration");
        return;
    }
    AVF_INFO(TAG, "export start: dur=%lldms fps=%d %dx%d audio=%dHz/ch%d -> %s",
             (long long)(dur_ns / 1'000'000), fps, cfg.width, cfg.height,
             aenc_cfg.sample_rate, aenc_cfg.channels, cfg.output_url.c_str());

    // --- audio worker thread (Mixer -> S16 -> AAC encoder) -----------------
    // Runs concurrently with the video lockstep loop. The muxer's writer
    // thread interleaves both streams by PTS, with the bounded lead window
    // back-pressuring whichever side runs ahead.
    impl_->audio_thread = std::thread([this] {
        // P1: render the WHOLE audio timeline in parallel (per-clip workers),
        // then feed the result to the AAC encoder. This overlaps the long
        // time-stretch pole with the video loop instead of serialising it.
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<float> mixed;
        int64_t            total_frames = 0;
        if (auto rc = impl_->mixer->render_parallel(mixed, total_frames); !rc) {
            AVF_ERROR(TAG, "audio worker: render_parallel failed: %s",
                      rc.error().message().c_str());
            impl_->audio_failed.store(true, std::memory_order_release);
            impl_->aenc->signal_eos();
            impl_->audio_done.store(true, std::memory_order_release);
            return;
        }
        const auto t1 = std::chrono::steady_clock::now();
        AVF_INFO(TAG, "audio worker: parallel render %lldms (%lld frames)",
                 (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                     t1 - t0)
                     .count(),
                 (long long)total_frames);

        // Feed the mixed buffer to the encoder in canonical blocks. PTS is
        // accumulated as cursor += frames_to_ns(n), identical to the serial
        // mixer's block timestamps.
        int64_t pos       = 0;
        int64_t cursor_ns = 0;
        while (pos < total_frames) {
            if (cancel_.load(std::memory_order_acquire)) break;
            const int64_t n   = std::min<int64_t>(kAudioBlockFrames, total_frames - pos);
            const size_t  off = static_cast<size_t>(pos) * kAudioChannels;
            const size_t  cnt = static_cast<size_t>(n) * kAudioChannels;
            AudioBlock    blk;
            blk.frames  = n;
            blk.silent  = false;
            blk.pts     = ClockTime(cursor_ns);
            blk.samples.assign(mixed.begin() + static_cast<long>(off),
                               mixed.begin() + static_cast<long>(off + cnt));
            if (auto pcm = f32_block_to_s16_buffer(blk, blk.pts)) {
                const auto fr = impl_->aenc->feed_pcm(pcm);
                if (fr != FlowReturn::Ok && fr != FlowReturn::Flushing) {
                    AVF_ERROR(TAG, "audio worker: feed_pcm failed: %d",
                              static_cast<int>(fr));
                    impl_->audio_failed.store(true, std::memory_order_release);
                    break;
                }
            }
            cursor_ns += frames_to_ns(n, kAudioRate);
            pos += n;
        }
        AVF_INFO(TAG, "audio worker: signalling EOS to AAC encoder");
        impl_->aenc->signal_eos();
        impl_->audio_done.store(true, std::memory_order_release);
    });

    // --- video lockstep loop (output-grid driven) --------------------------
    // For each grid time T = N/fps, Compositor::advance_to() streams every
    // track independently up to T (per-track hold/drop resampling) and
    // composites. Tracks that end early contribute black while longer tracks
    // keep producing.
    CachedFrame cur{};
    int64_t emitted = 0;
    bool    video_aborted = false;

    for (int64_t t = 0; t < dur_ns; t += fdur) {
        if (cancel_.load(std::memory_order_acquire)) {
            AVF_WARN(TAG, "export cancelled at %lldms", (long long)(t / 1'000'000));
            break;
        }
        bool all_eos = false;
        if (auto rc = impl_->comp->advance_to(ClockTime(t), cur, all_eos); !rc) {
            err = "export: advance_to(" + std::to_string(t / 1'000'000) +
                  "ms) failed: " + rc.error().message();
            video_aborted = true;
            break;
        }

        impl_->render_frame(cur, t);
        ++emitted;
        if (progress_cb_) progress_cb_(static_cast<double>(t) / dur_ns);

        if (all_eos) break;
    }
    AVF_INFO(TAG, "video lockstep: %lld grid frames rendered", (long long)emitted);

    // --- drain video encoder -----------------------------------------------
    // signal_eos() asks MediaCodec to finalise queued frames; the EOS-flagged
    // output -> EOS event -> muxer's video sink. The input Surface must stay
    // alive until the codec has consumed every queued buffer, so `win` is
    // kept until AFTER the muxer finalises.
    impl_->enc->signal_eos();

    // The audio worker signals EOS itself when it finishes. Wait for it so
    // both streams have entered drain before we wait on the muxer.
    if (impl_->audio_thread.joinable()) impl_->audio_thread.join();

    // --- wait for muxer to finalise (both streams' EOS + queues drained) ---
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (!impl_->mux->finished() && !impl_->mux->failed()) {
        if (std::chrono::steady_clock::now() > deadline) {
            AVF_ERROR(TAG, "export: timed out waiting for muxer to finalize");
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    if (video_aborted) {
        // err already set above
    } else if (impl_->mux->failed()) {
        err = "export: mux failed: " + impl_->mux->error_message();
    } else if (impl_->audio_failed.load(std::memory_order_acquire)) {
        err = "export: audio worker failed";
    } else if (impl_->mux->finished()) {
        ok_done = true;
    } else {
        err = "export: muxer did not finalize";
    }

    if (progress_cb_ && ok_done) progress_cb_(1.0);
    finish(ok_done, ok_done ? std::string("export complete") : err);
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
