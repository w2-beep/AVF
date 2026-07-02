#include "avf/platforms/android/filmstrip_renderer.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/native_window.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "avf/core/logger.h"
#include "avf/platforms/android/gl_util.h"             // gl_build_program
#include "avf/platforms/android/video_track_source.h"  // TextureLease (quad dtor)

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::FilmstripRenderer";

// Passthrough textured-quad program: clip-space position + uv, sampler2D.
const char* const kFilmVs = R"(#version 300 es
layout(location=0) in vec2 a_pos;
layout(location=1) in vec2 a_uv;
out vec2 v_uv;
void main() { v_uv = a_uv; gl_Position = vec4(a_pos, 0.0, 1.0); }
)";
const char* const kFilmFs = R"(#version 300 es
precision mediump float;
in vec2 v_uv;
out vec4 o_color;
uniform sampler2D u_tex;
// Force opaque: thumbnails are opaque frames; the surface's transparency comes
// only from the cleared (undrawn) regions, never from a frame's own alpha.
void main() { o_color = vec4(texture(u_tex, v_uv).rgb, 1.0); }
)";
}  // namespace

struct FilmstripRenderer::Impl {
    // Shared-EGL inputs (from the Compositor's sink group).
    EGLDisplay share_display = EGL_NO_DISPLAY;
    EGLContext share_context = EGL_NO_CONTEXT;

    // Owned by the render thread once started.
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext context = EGL_NO_CONTEXT;
    EGLConfig  config  = nullptr;
    EGLSurface surface = EGL_NO_SURFACE;   // window surface for `window`
    ANativeWindow* window = nullptr;       // currently bound window (thread-owned)
    int32_t surface_w = 0;
    int32_t surface_h = 0;

    // Tiling program (built lazily on the render thread once a surface is
    // current, since this context has no pbuffer to be current on before then).
    GLuint tile_prog = 0;
    GLint  u_tex     = -1;
    GLuint tile_vbo  = 0;

    std::thread             thread;
    std::mutex              mu;
    std::condition_variable cv;
    bool                    stop = false;

    // Serializes start()/stop() against concurrent callers. set_filmstrip_surface
    // reaches start() from BOTH the SurfaceHolder callbacks (main thread) and the
    // rebuild coroutine (dispatcher thread); without this the joinable() guard +
    // std::thread move-assignment race, reassigning an already-joinable thread ->
    // std::terminate. Kept separate from `mu` so it never overlaps the render
    // thread's own `mu` critical sections.
    std::mutex              life_mu;

    // Frame builder (the Compositor) + its scratch quad list, and the low-cadence
    // redraw toggle for picking up thumbnails filled while idle.
    FilmstripRenderer::FrameBuilder builder;
    std::vector<FilmstripQuad>      quads;
    bool                            continuous = false;

    // Anchor Presented reporting: `present_cb` is invoked after a swap only when the
    // tiled Filmstrip Anchor changes vs `last_presented_anchor`, so a re-anchor
    // fires once. INT64_MIN = nothing presented yet.
    FilmstripRenderer::PresentCallback present_cb;
    int64_t                            last_presented_anchor = INT64_MIN;

    // Pending window rebind: `pending_window` is the next window (nullptr =
    // detach); `window_dirty` marks a change to apply on the render thread. We
    // hold a reference on the pending window until it is adopted/dropped.
    ANativeWindow* pending_window = nullptr;
    bool           window_dirty   = false;
    bool           invalidate     = true;   // draw once on first attach

    // Render-thread: adopt any pending window (create/destroy the EGLSurface).
    void apply_window_change() {
        ANativeWindow* next = nullptr;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (!window_dirty) return;
            window_dirty = false;
            next = pending_window;
            pending_window = nullptr;
        }
        // Tear the old surface down first (its window is going away or changing).
        if (surface != EGL_NO_SURFACE) {
            eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroySurface(display, surface);
            surface = EGL_NO_SURFACE;
        }
        if (window) {
            ANativeWindow_release(window);
            window = nullptr;
        }
        surface_w = surface_h = 0;
        window = next;   // reference ownership transferred from set_surface()
        if (!window) {
            AVF_INFO(TAG, "surface detached");
            return;
        }
        surface = eglCreateWindowSurface(display, config, window, nullptr);
        if (surface == EGL_NO_SURFACE) {
            AVF_ERROR(TAG, "eglCreateWindowSurface failed: 0x%x", eglGetError());
            ANativeWindow_release(window);
            window = nullptr;
            return;
        }
        if (!eglMakeCurrent(display, surface, surface, context)) {
            AVF_ERROR(TAG, "eglMakeCurrent(window) failed: 0x%x", eglGetError());
            eglDestroySurface(display, surface);
            surface = EGL_NO_SURFACE;
            ANativeWindow_release(window);
            window = nullptr;
            return;
        }
        eglQuerySurface(display, surface, EGL_WIDTH, &surface_w);
        eglQuerySurface(display, surface, EGL_HEIGHT, &surface_h);
        invalidate = true;
        AVF_INFO(TAG, "surface attached: %dx%d", surface_w, surface_h);
    }

    // Render-thread: build the tiling program (context must be current).
    bool ensure_program() {
        if (tile_prog) return true;
        tile_prog = gl_build_program(kFilmVs, kFilmFs);
        if (!tile_prog) {
            AVF_ERROR(TAG, "gl_build_program failed");
            return false;
        }
        u_tex = glGetUniformLocation(tile_prog, "u_tex");
        glGenBuffers(1, &tile_vbo);
        return true;
    }

    // Render-thread: draw one frame into the window surface — clear the band, then
    // tile the thumbnail quads the builder produced (ADR-0044). uv maps the whole
    // thumbnail into each cell; v is flipped for the GL bottom-left sampling
    // convention so frames are upright.
    void draw() {
        if (surface == EGL_NO_SURFACE) return;
        if (!eglMakeCurrent(display, surface, surface, context)) {
            AVF_WARN(TAG, "draw: eglMakeCurrent failed: 0x%x", eglGetError());
            return;
        }
        glViewport(0, 0, surface_w, surface_h);
        // Fully transparent: the surface is TRANSLUCENT, so only the opaque
        // thumbnail quads below are visible; the rest lets the Compose timeline
        // (empty-track background, ruler) show through — no full-width band.
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

        FilmstripRenderer::FrameBuilder b;
        {
            std::lock_guard<std::mutex> lk(mu);
            b = builder;
        }
        quads.clear();
        int64_t anchor = INT64_MIN;
        if (b && ensure_program()) b(surface_w, surface_h, quads, anchor);

        if (!quads.empty()) {
            glUseProgram(tile_prog);
            glActiveTexture(GL_TEXTURE0);
            if (u_tex >= 0) glUniform1i(u_tex, 0);
            glBindBuffer(GL_ARRAY_BUFFER, tile_vbo);
            glEnableVertexAttribArray(0);
            glEnableVertexAttribArray(1);
            const float fw = static_cast<float>(surface_w);
            const float fh = static_cast<float>(surface_h);
            for (const auto& q : quads) {
                if (!q.texture) continue;
                const float l =  q.dst_x / fw * 2.0f - 1.0f;
                const float r = (q.dst_x + q.dst_w) / fw * 2.0f - 1.0f;
                const float t = 1.0f -  q.dst_y / fh * 2.0f;
                const float bo = 1.0f - (q.dst_y + q.dst_h) / fh * 2.0f;
                // Same orientation as the default full-frame draw: screen-top
                // samples vmax (v1), screen-bottom vmin (v0); left=u0, right=u1.
                const float verts[16] = {
                    l,  t,  q.u0, q.v1,
                    l,  bo, q.u0, q.v0,
                    r,  t,  q.u1, q.v1,
                    r,  bo, q.u1, q.v0,
                };
                glBindTexture(GL_TEXTURE_2D, q.texture);
                glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_DYNAMIC_DRAW);
                glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void*)0);
                glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void*)8);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            }
            glDisableVertexAttribArray(0);
            glDisableVertexAttribArray(1);
            glBindTexture(GL_TEXTURE_2D, 0);
        }
        eglSwapBuffers(display, surface);
        quads.clear();  // release texture leases after present

        // Anchor Presented: report once per anchor change, outside `mu` (the callback
        // hops into the host across JNI). Only when the builder actually tiled an
        // anchor (INT64_MIN = builder produced nothing this frame).
        if (anchor != INT64_MIN && anchor != last_presented_anchor) {
            last_presented_anchor = anchor;
            FilmstripRenderer::PresentCallback cb;
            {
                std::lock_guard<std::mutex> lk(mu);
                cb = present_cb;
            }
            if (cb) cb(anchor);
        }
    }

    bool init_egl() {
        display = share_display ? share_display : eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (display == EGL_NO_DISPLAY) {
            AVF_ERROR(TAG, "no EGL display");
            return false;
        }
        EGLint maj = 0, min = 0;
        eglInitialize(display, &maj, &min);   // idempotent; sink already init'd it

        const EGLint cfg_attrs[] = {
            EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
            EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
            EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
            // Alpha channel so the Filmstrip Surface can be TRANSLUCENT: only the
            // thumbnail quads are opaque; everywhere else (before a clip's start /
            // after its end, and any unfilled gap) stays fully transparent so the
            // Compose timeline background shows through instead of an opaque band.
            EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0,
            EGL_NONE,
        };
        EGLint num = 0;
        if (!eglChooseConfig(display, cfg_attrs, &config, 1, &num) || num < 1) {
            AVF_ERROR(TAG, "eglChooseConfig failed: 0x%x", eglGetError());
            return false;
        }
        const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
        context = eglCreateContext(display, config,
                                   share_context ? share_context : EGL_NO_CONTEXT,
                                   ctx_attrs);
        if (context == EGL_NO_CONTEXT) {
            AVF_ERROR(TAG, "eglCreateContext failed: 0x%x", eglGetError());
            return false;
        }
        return true;
    }

    void teardown_egl() {
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (surface != EGL_NO_SURFACE) { eglDestroySurface(display, surface); surface = EGL_NO_SURFACE; }
        if (window) { ANativeWindow_release(window); window = nullptr; }
        if (context != EGL_NO_CONTEXT) { eglDestroyContext(display, context); context = EGL_NO_CONTEXT; }
        // Do NOT eglTerminate(display): it is the shared sink display.
    }

    void render_loop() {
        if (!init_egl()) {
            AVF_ERROR(TAG, "init_egl failed; renderer inert");
            return;
        }
        AVF_INFO(TAG, "render thread up");
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(mu);
                // While `continuous` (a visible range exists) wake on a low-cadence
                // timer too, so thumbnails the background sweep fills while the user
                // is idle appear without a host nudge.
                if (continuous) {
                    cv.wait_for(lk, std::chrono::milliseconds(200), [this] {
                        return stop || window_dirty || invalidate;
                    });
                } else {
                    cv.wait(lk, [this] {
                        return stop || window_dirty || invalidate;
                    });
                }
                if (stop) break;
            }
            apply_window_change();
            bool want_draw;
            {
                std::lock_guard<std::mutex> lk(mu);
                want_draw = invalidate || continuous;  // continuous → redraw a tick
                invalidate = false;
            }
            if (want_draw) draw();
        }
        teardown_egl();
        AVF_INFO(TAG, "render thread exit");
    }
};

FilmstripRenderer::FilmstripRenderer() : impl_(std::make_unique<Impl>()) {}
FilmstripRenderer::~FilmstripRenderer() { stop(); }

bool FilmstripRenderer::start(void* egl_display, void* egl_share_context) {
    std::lock_guard<std::mutex> life(impl_->life_mu);
    if (impl_->thread.joinable()) return true;   // already started
    impl_->share_display = static_cast<EGLDisplay>(egl_display);
    impl_->share_context = static_cast<EGLContext>(egl_share_context);
    impl_->stop = false;
    impl_->thread = std::thread([this] { impl_->render_loop(); });
    return true;
}

void FilmstripRenderer::stop() {
    std::lock_guard<std::mutex> life(impl_->life_mu);
    if (!impl_->thread.joinable()) {
        // Not started, but a pending window reference may still be held.
        if (impl_->pending_window) {
            ANativeWindow_release(impl_->pending_window);
            impl_->pending_window = nullptr;
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->stop = true;
    }
    impl_->cv.notify_all();
    impl_->thread.join();
    if (impl_->pending_window) {
        ANativeWindow_release(impl_->pending_window);
        impl_->pending_window = nullptr;
    }
}

void FilmstripRenderer::set_surface(void* window) {
    auto* w = static_cast<ANativeWindow*>(window);
    if (w) ANativeWindow_acquire(w);   // hold until the render thread adopts it
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (impl_->pending_window) ANativeWindow_release(impl_->pending_window);
        impl_->pending_window = w;
        impl_->window_dirty   = true;
    }
    impl_->cv.notify_all();
}

void FilmstripRenderer::invalidate() {
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->invalidate = true;
    }
    impl_->cv.notify_all();
}

void FilmstripRenderer::set_frame_builder(FrameBuilder builder) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->builder = std::move(builder);
}

void FilmstripRenderer::set_present_callback(PresentCallback cb) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->present_cb = std::move(cb);
}

void FilmstripRenderer::set_continuous(bool on) {
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (impl_->continuous == on) return;
        impl_->continuous = on;
    }
    impl_->cv.notify_all();
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
