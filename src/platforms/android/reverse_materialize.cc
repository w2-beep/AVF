#include "avf/platforms/android/reverse_materialize.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#include "avf/core/audio_time.h"   // frames_to_ns
#include "avf/core/buffer.h"
#include "avf/core/element.h"      // State, StateChangeReturn
#include "avf/core/error.h"
#include "avf/core/logger.h"
#include "avf/core/memory.h"
#include "avf/core/pad.h"
#include "avf/platforms/android/android_audio_encoder.h"
#include "avf/platforms/android/android_video_encoder.h"
#include "avf/platforms/android/audio_track_source.h"
#include "avf/platforms/android/gl_util.h"
#include "avf/platforms/android/video_track_source.h"
#include "avf/platforms/ffmpeg/ffmpeg_mux_sink.h"

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::android::ReverseMaterialize";

// Identity passthrough — same convention as ExportSession's encoder blit. The
// reversed rendition keeps the source's exact dimensions, so no aspect-fit.
constexpr const char* kVertexShader = R"(#version 300 es
in vec2 a_pos;
in vec2 a_uv;
out vec2 v_uv;
void main() {
    gl_Position = vec4(a_pos, 0.0, 1.0);
    v_uv = a_uv;
}
)";

constexpr const char* kFragPassthrough = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
void main() { frag = texture(u_tex, v_uv); }
)";

constexpr int kFps = 30;  // re-encode cadence (generation loss accepted, ADR-0031)

// S16LE PCM buffer from an interleaved f32 frame range, for the AAC encoder.
BufferPtr s16_buffer_from_f32(const float* src, int64_t frames, int64_t pts_ns) {
    if (frames <= 0) return nullptr;
    const size_t total = static_cast<size_t>(frames) * kAudioChannels;
    auto buf = Buffer::create_allocated(total * sizeof(int16_t));
    if (!buf || buf->memory_count() == 0) return nullptr;
    MapInfo info{};
    if (!buf->memory_at(0)->map(MapMode::Write, &info) || !info.data) return nullptr;
    auto* dst = static_cast<int16_t*>(info.data);
    for (size_t i = 0; i < total; ++i) {
        float s = src ? src[i] : 0.0f;
        if (s != s) s = 0.0f;
        if (s > 1.0f) s = 1.0f;
        if (s < -1.0f) s = -1.0f;
        dst[i] = static_cast<int16_t>(s >= 0.0f ? s * 32767.0f + 0.5f
                                                : s * 32768.0f - 0.5f);
    }
    buf->memory_at(0)->unmap(&info);
    buf->pts = ClockTime(pts_ns);
    return buf;
}

// Owns the master GL context + encoder Surface blit, mirroring ExportSession.
struct GlBlit {
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLConfig  cfg = nullptr;
    EGLSurface win = EGL_NO_SURFACE;
    GLuint     prog = 0;
    GLint      u_tex = -1, a_pos = -1, a_uv = -1;
    GlQuad     quad;
    int        w = 0, h = 0;
    PFNEGLPRESENTATIONTIMEANDROIDPROC present_time = nullptr;

    bool init_context() {
        dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, nullptr, nullptr)) return false;
        const EGLint cfg_attrs[] = {
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
            EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
            EGL_RECORDABLE_ANDROID, 1, EGL_NONE};
        EGLint n = 0;
        if (!eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &n) || n < 1) return false;
        const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
        if (ctx == EGL_NO_CONTEXT) return false;
        present_time = reinterpret_cast<PFNEGLPRESENTATIONTIMEANDROIDPROC>(
            eglGetProcAddress("eglPresentationTimeANDROID"));
        return true;
    }

    bool wrap_surface(NativeWindowHandle anw) {
        win = eglCreateWindowSurface(dpy, cfg,
                                     reinterpret_cast<EGLNativeWindowType>(anw),
                                     nullptr);
        if (win == EGL_NO_SURFACE) return false;
        if (eglMakeCurrent(dpy, win, win, ctx) != EGL_TRUE) return false;
        prog = gl_build_program(kVertexShader, kFragPassthrough);
        if (!prog) return false;
        u_tex = glGetUniformLocation(prog, "u_tex");
        a_pos = glGetAttribLocation(prog, "a_pos");
        a_uv  = glGetAttribLocation(prog, "a_uv");
        return quad.init();
    }

    void blit(const CachedFrame& f, int64_t pts_ns) {
        eglMakeCurrent(dpy, win, win, ctx);
        glViewport(0, 0, w, h);
        glClearColor(0.f, 0.f, 0.f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT);
        if (!f.black && f.texture != 0) {
            glUseProgram(prog);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, f.texture);
            glUniform1i(u_tex, 0);
            quad.draw(a_pos, a_uv);
            glBindTexture(GL_TEXTURE_2D, 0);
        }
        if (present_time) present_time(dpy, win, pts_ns);
        eglSwapBuffers(dpy, win);
    }

    void teardown() {
        if (dpy == EGL_NO_DISPLAY) return;
        if (ctx != EGL_NO_CONTEXT && win != EGL_NO_SURFACE) {
            eglMakeCurrent(dpy, win, win, ctx);
            if (prog) { glDeleteProgram(prog); prog = 0; }
            quad.teardown();
        }
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (win != EGL_NO_SURFACE) { eglDestroySurface(dpy, win); win = EGL_NO_SURFACE; }
        if (ctx != EGL_NO_CONTEXT) { eglDestroyContext(dpy, ctx); ctx = EGL_NO_CONTEXT; }
    }
};

}  // namespace

Result<void> materialize_reversed_rendition(
    const std::string& source_uri, const std::string& output_path,
    const std::function<void(double)>& progress, const std::atomic<bool>& cancel) {
    GlBlit gl;
    if (!gl.init_context()) {
        return fail(ErrorCode::InvalidState, "reverse: master GL init failed");
    }

    // --- source video (random access, sampled backward) -------------------
    VideoTrackSource vsrc("reverse-vsrc");
    vsrc.set_source_url(source_uri);
    vsrc.set_shared_egl_context(gl.dpy, gl.ctx, gl.cfg);
    if (auto rc = vsrc.open(); !rc) {
        gl.teardown();
        return fail(ErrorCode::InvalidState,
                    "reverse: open source video failed: " + rc.error().message());
    }
    const ClockTime dur = vsrc.duration();
    const int64_t dur_ns = dur.is_valid() ? dur.nanoseconds() : 0;
    if (dur_ns <= 0) {
        vsrc.close();
        gl.teardown();
        return fail(ErrorCode::InvalidArgument, "reverse: source has no duration");
    }

    // Probe dimensions from the first frame (also warms the decoder).
    CachedFrame probe{};
    if (auto rc = vsrc.get_frame_at(ClockTime(0), probe); !rc || probe.width <= 0) {
        vsrc.close();
        gl.teardown();
        return fail(ErrorCode::InvalidState, "reverse: could not read source dims");
    }
    gl.w = probe.width;
    gl.h = probe.height;
    const int64_t bitrate = std::clamp<int64_t>(
        static_cast<int64_t>(gl.w) * gl.h * kFps / 8, 4'000'000, 20'000'000);

    // --- encoders + muxer (standalone wiring, ExportSession pattern) -------
    AndroidVideoEncoder enc("reverse-venc");
    VideoEncoderConfig venc;
    venc.mime = "video/avc";
    venc.width = gl.w;
    venc.height = gl.h;
    venc.bitrate_bps = static_cast<int32_t>(bitrate);
    venc.framerate = kFps;
    venc.i_frame_interval = 2;
    enc.set_config(venc);
    enc.set_input_mode(VideoEncoderInputMode::Surface);

    AndroidAudioEncoder aenc("reverse-aenc");
    AudioEncoderConfig aenc_cfg;
    aenc_cfg.mime = "audio/mp4a-latm";
    aenc_cfg.sample_rate = kAudioRate;
    aenc_cfg.channels = kAudioChannels;
    aenc_cfg.bitrate_bps = 192'000;
    aenc.set_config(aenc_cfg);

    ffmpeg::FfmpegMuxSink mux("reverse-mux");
    mux.set_output_url(output_path);
    mux.set_video_format(venc.mime, gl.w, gl.h, kFps);
    mux.set_audio_format("audio/mp4a-latm", kAudioRate, kAudioChannels);

    auto teardown = [&](bool join_audio) {
        enc.change_state(State::Null);
        aenc.change_state(State::Null);
        mux.change_state(State::Null);
        vsrc.close();
        gl.teardown();
        (void)join_audio;
    };

    if (!Pad::link(enc.src_pad(), mux.video_sink_pad()) ||
        !Pad::link(aenc.src_pad(), mux.audio_sink_pad())) {
        teardown(false);
        return fail(ErrorCode::InvalidState, "reverse: encoder -> mux link failed");
    }
    if (mux.change_state(State::Paused) == StateChangeReturn::Failure ||
        mux.change_state(State::Playing) == StateChangeReturn::Failure ||
        enc.change_state(State::Paused) == StateChangeReturn::Failure ||
        enc.change_state(State::Playing) == StateChangeReturn::Failure ||
        aenc.change_state(State::Paused) == StateChangeReturn::Failure ||
        aenc.change_state(State::Playing) == StateChangeReturn::Failure) {
        teardown(false);
        return fail(ErrorCode::InvalidState, "reverse: encoder/mux start failed");
    }

    NativeWindowHandle anw = enc.input_surface();
    if (!anw || !gl.wrap_surface(anw)) {
        teardown(false);
        return fail(ErrorCode::InvalidState, "reverse: encoder input Surface/GL failed");
    }

    AVF_INFO(TAG, "reverse start: %dx%d %dfps %lldkbps dur=%lldms %s -> %s", gl.w,
             gl.h, kFps, (long long)(bitrate / 1000),
             (long long)(dur_ns / 1'000'000), source_uri.c_str(),
             output_path.c_str());

    // --- audio worker: decode forward, reverse by frame, feed AAC ----------
    std::atomic<bool> audio_failed{false};
    std::thread audio_thread([&] {
        AudioTrackSource asrc("reverse-asrc");
        asrc.set_source_url(source_uri);
        const bool opened = static_cast<bool>(asrc.open());
        const bool has_audio = opened && asrc.has_audio();

        std::vector<float> fwd;  // interleaved, kAudioChannels-major
        if (has_audio) {
            bool eos = false;
            AudioBlock blk;
            while (!eos && !cancel.load(std::memory_order_acquire)) {
                if (auto rc = asrc.advance_next(blk, eos); !rc) break;
                const int64_t frames = blk.frames;
                if (frames <= 0) continue;
                const size_t need = static_cast<size_t>(frames) * kAudioChannels;
                const size_t base = fwd.size();
                fwd.resize(base + need, 0.0f);
                if (!blk.silent && !blk.samples.empty()) {
                    const size_t n = std::min(need, blk.samples.size());
                    std::copy(blk.samples.begin(), blk.samples.begin() + n,
                              fwd.begin() + static_cast<long>(base));
                }
            }
        }
        asrc.close();

        // No audio (or empty): fill silence for the whole duration so the
        // rendition has a consistent A/V shape (ADR-0031: audio bundled).
        int64_t total_frames = static_cast<int64_t>(fwd.size()) / kAudioChannels;
        if (total_frames <= 0) {
            total_frames = (dur_ns / 1'000'000'000.0) * kAudioRate;
            fwd.assign(static_cast<size_t>(total_frames) * kAudioChannels, 0.0f);
        }

        // Reverse by FRAME (keep L/R within a frame), then feed in blocks.
        std::vector<float> rev(fwd.size());
        for (int64_t i = 0; i < total_frames; ++i) {
            const int64_t src = total_frames - 1 - i;
            for (int c = 0; c < kAudioChannels; ++c) {
                rev[static_cast<size_t>(i) * kAudioChannels + c] =
                    fwd[static_cast<size_t>(src) * kAudioChannels + c];
            }
        }

        int64_t pos = 0, cursor_ns = 0;
        while (pos < total_frames && !cancel.load(std::memory_order_acquire)) {
            const int64_t n = std::min<int64_t>(kAudioBlockFrames, total_frames - pos);
            const float* p = rev.data() + static_cast<size_t>(pos) * kAudioChannels;
            if (auto pcm = s16_buffer_from_f32(p, n, cursor_ns)) {
                const auto fr = aenc.feed_pcm(pcm);
                if (fr != FlowReturn::Ok && fr != FlowReturn::Flushing) {
                    audio_failed.store(true, std::memory_order_release);
                    break;
                }
            }
            cursor_ns += frames_to_ns(n, kAudioRate);
            pos += n;
        }
        aenc.signal_eos();
    });

    // --- video loop: sample the source backward on a fps grid --------------
    const int64_t fdur = 1'000'000'000LL / kFps;
    int64_t emitted = 0;
    bool video_aborted = false;
    for (int64_t t = 0; t < dur_ns; t += fdur) {
        if (cancel.load(std::memory_order_acquire)) { video_aborted = true; break; }
        int64_t src_t = dur_ns - 1 - t;
        if (src_t < 0) src_t = 0;
        CachedFrame f{};
        if (auto rc = vsrc.get_frame_at(ClockTime(src_t), f); !rc) {
            video_aborted = true;
            break;
        }
        gl.blit(f, t);
        ++emitted;
        if (progress) progress(static_cast<double>(t) / dur_ns);
    }
    enc.signal_eos();
    if (audio_thread.joinable()) audio_thread.join();

    // --- wait for the muxer to finalise ------------------------------------
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!mux.finished() && !mux.failed()) {
        if (std::chrono::steady_clock::now() > deadline) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    std::string err;
    bool ok_done = false;
    if (video_aborted) {
        err = "reverse: aborted";
    } else if (mux.failed()) {
        err = "reverse: mux failed: " + mux.error_message();
    } else if (audio_failed.load(std::memory_order_acquire)) {
        err = "reverse: audio worker failed";
    } else if (mux.finished()) {
        ok_done = true;
    } else {
        err = "reverse: mux did not finalize";
    }
    AVF_INFO(TAG, "reverse done: ok=%d frames=%lld %s", ok_done, (long long)emitted,
             ok_done ? output_path.c_str() : err.c_str());

    teardown(true);
    if (progress && ok_done) progress(1.0);
    if (ok_done) return ok();
    return fail(ErrorCode::InvalidState, err);
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
