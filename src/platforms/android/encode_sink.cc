#include "avf/platforms/android/encode_sink.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#include <algorithm>
#include <cstring>
#include <thread>

#include "avf/core/aspect_fit.h"
#include "avf/core/buffer.h"
#include "avf/core/element.h"   // State, StateChangeReturn
#include "avf/core/logger.h"
#include "avf/core/memory.h"
#include "avf/core/pad.h"
#include "avf/platforms/android/android_audio_encoder.h"
#include "avf/platforms/android/android_video_encoder.h"
#include "avf/platforms/android/gl_util.h"
#include "avf/platforms/android/video_track_source.h"  // CachedFrame
#include "avf/platforms/ffmpeg/ffmpeg_mux_sink.h"

namespace avf {
namespace android {

namespace {

// Single passthrough sampler2D program shared by both callers. `u_xform` stays
// identity (the fit is expressed via the viewport, not the UV transform), so
// the composited/source texture blits with the same orientation/UV convention
// as the preview scrub-present path.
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

// Interleaved f32 -> S16LE PCM Buffer for the AAC encoder. The float range is
// soft-limited upstream (Mixer) or bounded by decode; clamp here is a defensive
// belt against NaN / corner values. Silence (null src) fills zeros.
BufferPtr f32_to_s16_buffer(const float* src, int64_t frames, int channels,
                            int64_t pts_ns) {
    if (frames <= 0) return nullptr;
    const size_t total = static_cast<size_t>(frames) * static_cast<size_t>(channels);
    auto buf = Buffer::create_allocated(total * sizeof(int16_t));
    if (!buf || buf->memory_count() == 0) return nullptr;
    MapInfo info{};
    if (!buf->memory_at(0)->map(MapMode::Write, &info) || !info.data) return nullptr;
    auto* dst = static_cast<int16_t*>(info.data);
    for (size_t i = 0; i < total; ++i) {
        float s = src ? src[i] : 0.0f;
        if (s != s) s = 0.0f;
        if (s >  1.0f) s =  1.0f;
        if (s < -1.0f) s = -1.0f;
        dst[i] = static_cast<int16_t>(s >= 0.0f ? s * 32767.0f + 0.5f
                                                : s * 32768.0f - 0.5f);
    }
    buf->memory_at(0)->unmap(&info);
    buf->pts = ClockTime(pts_ns);
    return buf;
}

}  // namespace

struct EncodeSink::Impl {
    std::string tag;

    // Master GL context (window-capable, EGL_RECORDABLE_ANDROID) wrapping the
    // encoder's input Surface; shared with the caller's frame source.
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLConfig  egl_cfg = nullptr;
    EGLSurface win = EGL_NO_SURFACE;

    GLuint prog = 0;
    GLint  u_tex = -1, u_xform = -1, a_pos = -1, a_uv = -1;
    GlQuad quad;
    PFNEGLPRESENTATIONTIMEANDROIDPROC present_time = nullptr;

    int       out_w = 0, out_h = 0;
    int       channels = 2;
    FitPolicy fit = FitPolicy::Stretch;

    std::unique_ptr<AndroidVideoEncoder>   enc;
    std::unique_ptr<AndroidAudioEncoder>   aenc;
    std::unique_ptr<ffmpeg::FfmpegMuxSink> mux;

    bool init_master_gl() {
        dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, nullptr, nullptr)) {
            return false;
        }
        // EGL_RECORDABLE_ANDROID is mandatory when the EGLSurface wraps a
        // MediaCodec encoder input Surface: it tells the driver to allocate
        // buffers in a layout the video encoder can consume. Without it the
        // encoder reads uninitialised/black buffers (on-screen preview needs no
        // such flag — hence preview is fine while an unflagged encode is black).
        const EGLint cfg_attrs[] = {
            EGL_RENDERABLE_TYPE,    EGL_OPENGL_ES3_BIT,
            EGL_SURFACE_TYPE,       EGL_WINDOW_BIT,
            EGL_RED_SIZE,   8, EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE,  8, EGL_ALPHA_SIZE, 8,
            EGL_RECORDABLE_ANDROID, 1,
            EGL_NONE};
        EGLint n = 0;
        if (!eglChooseConfig(dpy, cfg_attrs, &egl_cfg, 1, &n) || n < 1) return false;
        const EGLint ctx_attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        ctx = eglCreateContext(dpy, egl_cfg, EGL_NO_CONTEXT, ctx_attrs);
        if (ctx == EGL_NO_CONTEXT) return false;
        present_time = reinterpret_cast<PFNEGLPRESENTATIONTIMEANDROIDPROC>(
            eglGetProcAddress("eglPresentationTimeANDROID"));
        return true;
    }

    bool wrap_surface_and_program(NativeWindowHandle anw) {
        win = eglCreateWindowSurface(dpy, egl_cfg,
                                     reinterpret_cast<EGLNativeWindowType>(anw),
                                     nullptr);
        if (win == EGL_NO_SURFACE) return false;
        if (eglMakeCurrent(dpy, win, win, ctx) != EGL_TRUE) return false;
        prog = gl_build_program(kVertexShader, kFragPassthrough);
        if (!prog) return false;
        u_tex   = glGetUniformLocation(prog, "u_tex");
        u_xform = glGetUniformLocation(prog, "u_xform");
        a_pos   = glGetAttribLocation(prog, "a_pos");
        a_uv    = glGetAttribLocation(prog, "a_uv");
        return quad.init();
    }

    void teardown_gl() {
        if (dpy == EGL_NO_DISPLAY) return;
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

EncodeSink::EncodeSink(std::string tag) : impl_(std::make_unique<Impl>()) {
    impl_->tag = std::move(tag);
}

EncodeSink::~EncodeSink() {
    // Caller must already have closed any frame source sharing our GL context.
    // Tear down in reverse of bring-up: GL (wraps the encoder Surface) first,
    // then the encoders + muxer.
    impl_->teardown_gl();
    if (impl_->enc)  impl_->enc->change_state(State::Null);
    if (impl_->aenc) impl_->aenc->change_state(State::Null);
    if (impl_->mux)  impl_->mux->change_state(State::Null);
}

Result<void> EncodeSink::init_gl() {
    if (!impl_->init_master_gl()) {
        return fail(ErrorCode::InvalidState,
                    impl_->tag + ": master GL context init failed");
    }
    return ok();
}

EGLDisplay EncodeSink::gl_display() const noexcept { return impl_->dpy; }
EGLContext EncodeSink::gl_context() const noexcept { return impl_->ctx; }
EGLConfig  EncodeSink::gl_config()  const noexcept { return impl_->egl_cfg; }

Result<void> EncodeSink::open(const EncodeVideoParams& video,
                              const EncodeAudioParams& audio,
                              const std::string&       output_url) {
    if (impl_->dpy == EGL_NO_DISPLAY) {
        return fail(ErrorCode::InvalidState, impl_->tag + ": init_gl() not called");
    }
    if (video.width <= 0 || video.height <= 0) {
        return fail(ErrorCode::InvalidArgument, impl_->tag + ": invalid video dims");
    }
    impl_->out_w    = video.width;
    impl_->out_h    = video.height;
    impl_->channels = audio.channels;
    impl_->fit      = video.fit;

    // --- video encoder (Surface input) -------------------------------------
    impl_->enc = std::make_unique<AndroidVideoEncoder>(impl_->tag + "-venc");
    VideoEncoderConfig venc;
    venc.mime             = video.mime;
    venc.width            = video.width;
    venc.height           = video.height;
    venc.bitrate_bps      = static_cast<int32_t>(video.bitrate_bps);
    venc.framerate        = video.framerate;
    venc.i_frame_interval = video.i_frame_interval;
    impl_->enc->set_config(venc);
    impl_->enc->set_input_mode(VideoEncoderInputMode::Surface);

    // --- audio encoder (AAC, Buffer input, S16LE) --------------------------
    impl_->aenc = std::make_unique<AndroidAudioEncoder>(impl_->tag + "-aenc");
    AudioEncoderConfig aenc_cfg;
    aenc_cfg.mime        = "audio/mp4a-latm";
    aenc_cfg.sample_rate = audio.sample_rate;
    aenc_cfg.channels    = audio.channels;
    aenc_cfg.bitrate_bps = static_cast<int32_t>(audio.bitrate_bps);
    impl_->aenc->set_config(aenc_cfg);

    // --- muxer (multi-pad) -------------------------------------------------
    impl_->mux = std::make_unique<ffmpeg::FfmpegMuxSink>(impl_->tag + "-mux");
    impl_->mux->set_output_url(output_url);
    impl_->mux->set_video_format(venc.mime, video.width, video.height,
                                 video.framerate);
    impl_->mux->set_audio_format("audio/mp4a-latm", audio.sample_rate,
                                 audio.channels);

    if (!Pad::link(impl_->enc->src_pad(), impl_->mux->video_sink_pad()) ||
        !Pad::link(impl_->aenc->src_pad(), impl_->mux->audio_sink_pad())) {
        return fail(ErrorCode::InvalidState, impl_->tag + ": encoder -> mux link failed");
    }

    // PAUSED creates + starts the codecs and exposes the video input Surface;
    // PLAYING wakes the muxer's writer thread.
    if (impl_->mux->change_state(State::Paused)  == StateChangeReturn::Failure ||
        impl_->mux->change_state(State::Playing) == StateChangeReturn::Failure ||
        impl_->enc->change_state(State::Paused)  == StateChangeReturn::Failure ||
        impl_->enc->change_state(State::Playing) == StateChangeReturn::Failure ||
        impl_->aenc->change_state(State::Paused) == StateChangeReturn::Failure ||
        impl_->aenc->change_state(State::Playing) == StateChangeReturn::Failure) {
        return fail(ErrorCode::InvalidState, impl_->tag + ": encoder/mux start failed");
    }

    NativeWindowHandle anw = impl_->enc->input_surface();
    if (!anw || !impl_->wrap_surface_and_program(anw)) {
        return fail(ErrorCode::InvalidState,
                    impl_->tag + ": encoder input Surface / GL program failed");
    }
    return ok();
}

void EncodeSink::push_frame(const CachedFrame& f, int64_t pts_ns) {
    eglMakeCurrent(impl_->dpy, impl_->win, impl_->win, impl_->ctx);
    glViewport(0, 0, impl_->out_w, impl_->out_h);
    glClearColor(0.f, 0.f, 0.f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);
    if (!f.black && f.texture != 0) {
        if (impl_->fit == FitPolicy::AspectFit) {
            // Fit the source canvas into the (possibly differently-shaped)
            // encoder surface without distorting it; bars stay black.
            const FitRect r = aspect_fit(f.width, f.height, impl_->out_w, impl_->out_h);
            glViewport(r.x, r.y, r.w, r.h);
        }
        glUseProgram(impl_->prog);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, f.texture);
        glUniform1i(impl_->u_tex, 0);
        glUniformMatrix4fv(impl_->u_xform, 1, GL_FALSE, kIdentity);
        impl_->quad.draw(impl_->a_pos, impl_->a_uv);
        glBindTexture(GL_TEXTURE_2D, 0);
        if (impl_->fit == FitPolicy::AspectFit) {
            glViewport(0, 0, impl_->out_w, impl_->out_h);
        }
    }
    if (impl_->present_time) impl_->present_time(impl_->dpy, impl_->win, pts_ns);
    eglSwapBuffers(impl_->dpy, impl_->win);
}

bool EncodeSink::push_audio_pcm(const float* interleaved, int64_t frames,
                                int64_t pts_ns) {
    auto pcm = f32_to_s16_buffer(interleaved, frames, impl_->channels, pts_ns);
    if (!pcm) return true;  // nothing to feed (frames<=0) is not an error
    const auto fr = impl_->aenc->feed_pcm(pcm);
    return fr == FlowReturn::Ok || fr == FlowReturn::Flushing;
}

void EncodeSink::finish_video() {
    if (impl_->enc) impl_->enc->signal_eos();
}

void EncodeSink::finish_audio() {
    if (impl_->aenc) impl_->aenc->signal_eos();
}

Result<void> EncodeSink::await_finalize(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!impl_->mux->finished() && !impl_->mux->failed()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return fail(ErrorCode::InvalidState,
                        impl_->tag + ": timed out waiting for muxer to finalize");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (impl_->mux->failed()) {
        return fail(ErrorCode::InvalidState,
                    impl_->tag + ": mux failed: " + impl_->mux->error_message());
    }
    if (!impl_->mux->finished()) {
        return fail(ErrorCode::InvalidState, impl_->tag + ": mux did not finalize");
    }
    return ok();
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
