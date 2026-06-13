// Shared GLES/EGL primitives (issue 0023).
//
// The Android video stack reimplemented the same GL boilerplate in three
// places — VideoTrackSource's GlFrameCache (OES->2D blit), the GL video sink's
// effect chain, and the Compositor's FBO over-blend / effect pass. This header
// hoists the genuinely-identical leaf primitives into one place so new
// compositing / effect code (issues 0017-0022) builds on a single tested base
// instead of a fourth copy:
//
//   - gl_compile_shader / gl_link_program / gl_build_program
//   - kGlFullscreenQuad + GlQuad (the full-screen quad VBO + its draw)
//   - GlHeadlessContext (a pbuffer-backed ES3 context sharing another context)
//
// Higher-level, site-specific concerns (which shaders, FBO ping-pong policy,
// SurfaceTexture wiring, the sink's window EGL surface) stay where they are.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include "avf/api/editor.h"   // ParamValue (for gl_set_uniform)

namespace avf {
namespace android {

// Compile one shader; logs and returns 0 on failure.
GLuint gl_compile_shader(GLenum type, const char* src) noexcept;

// Link a program from an already-compiled vs/fs; logs and returns 0 on
// failure. Does NOT delete the shaders (caller owns them).
GLuint gl_link_program(GLuint vs, GLuint fs) noexcept;

// Compile + link in one shot, deleting the intermediate shaders. Returns the
// linked program, or 0 on any failure. The context must be current.
GLuint gl_build_program(const char* vertex_src, const char* fragment_src) noexcept;

// Bind one Effect Definition parameter to its shader uniform (issue 0019 /
// ADR-0012). Dispatches on `value.kind` to glUniform1f / 2fv / 3fv / 4fv. A
// negative `location` (uniform absent or optimised out) is a silent no-op so
// callers don't need to gate on `glGetUniformLocation` returning -1. The
// program containing `location` must already be glUseProgram-bound.
void gl_set_uniform(GLint location, const ParamValue& value) noexcept;

// Full-screen quad: pos.xy in clip space, uv in [0,1], interleaved as
// {pos.x, pos.y, uv.x, uv.y} (stride 4 floats). Right-side-up identity quad —
// any vertical flip belongs in the sampling convention, not here.
extern const float kGlFullscreenQuad[16];

// A reusable full-screen-quad VBO + its draw. Upload once (init), then draw()
// binds the buffer, wires the two vec2 attributes at the given locations, and
// issues the triangle-strip. The owning context must be current for every call.
class GlQuad {
public:
    GlQuad() = default;
    ~GlQuad() { teardown(); }

    GlQuad(const GlQuad&)            = delete;
    GlQuad& operator=(const GlQuad&) = delete;

    bool init() noexcept;                              // gen + upload kGlFullscreenQuad
    void draw(GLint a_pos, GLint a_uv) const noexcept; // bind + attribs + drawArrays
    void teardown() noexcept;

    GLuint vbo() const noexcept { return vbo_; }
    bool   ready() const noexcept { return vbo_ != 0; }

private:
    GLuint vbo_ = 0;
};

// A headless (1x1 pbuffer) ES3 context that shares objects with another
// context — used for off-screen decode/blit (GlFrameCache) and the Compositor
// FBO passes, so textures created in the display sink's context are visible.
// Pass the display sink's EGLDisplay/EGLContext as the share pair.
class GlHeadlessContext {
public:
    GlHeadlessContext() = default;
    ~GlHeadlessContext() { teardown(); }

    GlHeadlessContext(const GlHeadlessContext&)            = delete;
    GlHeadlessContext& operator=(const GlHeadlessContext&) = delete;

    // Create the config/context/pbuffer and make it current. `share_display`
    // may be null (falls back to EGL_DEFAULT_DISPLAY); `share_context` is the
    // context to share objects with (null = no sharing).
    bool init(void* share_display, void* share_context) noexcept;

    // Make this context current (no-op if already current). Returns false if
    // not initialised or eglMakeCurrent fails.
    bool make_current() noexcept;

    // Unbind this context from the calling thread (if it is the current one).
    // An EGL context can only be current on one thread at a time, so a context
    // created/used during init() on one thread must be released before another
    // thread (e.g. a decode pump) can make_current() it — otherwise that bind
    // fails with EGL_BAD_ACCESS. Safe to call when not current.
    void release() noexcept;

    void teardown() noexcept;

    bool       ready()   const noexcept { return context_ != EGL_NO_CONTEXT; }
    EGLDisplay display() const noexcept { return display_; }
    EGLContext context() const noexcept { return context_; }
    EGLConfig  config()  const noexcept { return config_; }

private:
    EGLDisplay display_ = EGL_NO_DISPLAY;
    EGLContext context_ = EGL_NO_CONTEXT;
    EGLSurface pbuffer_ = EGL_NO_SURFACE;
    EGLConfig  config_  = nullptr;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
