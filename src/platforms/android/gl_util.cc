#include "avf/platforms/android/gl_util.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include "avf/core/logger.h"

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::gl_util";
}  // namespace

GLuint gl_compile_shader(GLenum type, const char* src) noexcept {
    GLuint sh = glCreateShader(type);
    if (!sh) return 0;
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint status = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &status);
    if (!status) {
        char log[512] = {0};
        glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
        AVF_ERROR(TAG, "shader compile failed: %s", log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

GLuint gl_link_program(GLuint vs, GLuint fs) noexcept {
    GLuint prog = glCreateProgram();
    if (!prog) return 0;
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    GLint status = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &status);
    if (!status) {
        char log[512] = {0};
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        AVF_ERROR(TAG, "program link failed: %s", log);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

GLuint gl_build_program(const char* vertex_src, const char* fragment_src) noexcept {
    GLuint vs = gl_compile_shader(GL_VERTEX_SHADER, vertex_src);
    GLuint fs = gl_compile_shader(GL_FRAGMENT_SHADER, fragment_src);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return 0;
    }
    GLuint prog = gl_link_program(vs, fs);
    glDeleteShader(vs);
    glDeleteShader(fs);
    return prog;
}

void gl_set_uniform(GLint location, const ParamValue& value) noexcept {
    if (location < 0) return;
    switch (value.kind) {
        case ParamValue::Kind::Float:
            glUniform1f(location, value.v[0]);
            break;
        case ParamValue::Kind::Vec2:
            glUniform2fv(location, 1, value.v.data());
            break;
        case ParamValue::Kind::Vec3:
            glUniform3fv(location, 1, value.v.data());
            break;
        case ParamValue::Kind::Vec4:
            glUniform4fv(location, 1, value.v.data());
            break;
    }
}

const float kGlFullscreenQuad[16] = {
    -1.0f, -1.0f, 0.0f, 0.0f,
     1.0f, -1.0f, 1.0f, 0.0f,
    -1.0f,  1.0f, 0.0f, 1.0f,
     1.0f,  1.0f, 1.0f, 1.0f,
};

bool GlQuad::init() noexcept {
    if (vbo_) return true;
    glGenBuffers(1, &vbo_);
    if (!vbo_) return false;
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(kGlFullscreenQuad), kGlFullscreenQuad,
                 GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    return true;
}

void GlQuad::draw(GLint a_pos, GLint a_uv) const noexcept {
    if (!vbo_) return;
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    if (a_pos >= 0) {
        glEnableVertexAttribArray(a_pos);
        glVertexAttribPointer(a_pos, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                              (void*)0);
    }
    if (a_uv >= 0) {
        glEnableVertexAttribArray(a_uv);
        glVertexAttribPointer(a_uv, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                              (void*)(2 * sizeof(float)));
    }
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void GlQuad::teardown() noexcept {
    if (vbo_) {
        glDeleteBuffers(1, &vbo_);
        vbo_ = 0;
    }
}

bool GlHeadlessContext::init(void* share_display, void* share_context) noexcept {
    if (context_ != EGL_NO_CONTEXT) return true;

    display_ = share_display ? static_cast<EGLDisplay>(share_display)
                             : eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (display_ == EGL_NO_DISPLAY) {
        AVF_ERROR(TAG, "headless: no EGL display");
        return false;
    }
    EGLint maj = 0, min = 0;
    eglInitialize(display_, &maj, &min);

    const EGLint cfg_attrs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE,    EGL_PBUFFER_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0,
        EGL_NONE,
    };
    EGLint num = 0;
    if (!eglChooseConfig(display_, cfg_attrs, &config_, 1, &num) || num < 1) {
        AVF_ERROR(TAG, "headless: eglChooseConfig failed: 0x%x", eglGetError());
        return false;
    }

    const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    context_ = eglCreateContext(display_, config_,
                                static_cast<EGLContext>(share_context),
                                ctx_attrs);
    if (context_ == EGL_NO_CONTEXT) {
        AVF_ERROR(TAG, "headless: eglCreateContext (shared) failed: 0x%x",
                  eglGetError());
        return false;
    }

    const EGLint pb_attrs[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
    pbuffer_ = eglCreatePbufferSurface(display_, config_, pb_attrs);
    if (pbuffer_ == EGL_NO_SURFACE) {
        AVF_ERROR(TAG, "headless: eglCreatePbufferSurface failed: 0x%x",
                  eglGetError());
        return false;
    }
    if (!eglMakeCurrent(display_, pbuffer_, pbuffer_, context_)) {
        AVF_ERROR(TAG, "headless: eglMakeCurrent failed: 0x%x", eglGetError());
        return false;
    }
    return true;
}

bool GlHeadlessContext::make_current() noexcept {
    if (display_ == EGL_NO_DISPLAY || context_ == EGL_NO_CONTEXT) return false;
    if (eglGetCurrentContext() == context_) return true;
    if (!eglMakeCurrent(display_, pbuffer_, pbuffer_, context_)) {
        AVF_ERROR(TAG, "headless: make_current failed: 0x%x", eglGetError());
        return false;
    }
    return true;
}

void GlHeadlessContext::release() noexcept {
    if (display_ == EGL_NO_DISPLAY) return;
    if (eglGetCurrentContext() != context_) return;  // not ours / already free
    eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

void GlHeadlessContext::teardown() noexcept {
    if (display_ == EGL_NO_DISPLAY) return;
    eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (pbuffer_ != EGL_NO_SURFACE) eglDestroySurface(display_, pbuffer_);
    if (context_ != EGL_NO_CONTEXT) eglDestroyContext(display_, context_);
    pbuffer_ = EGL_NO_SURFACE;
    context_ = EGL_NO_CONTEXT;
    display_ = EGL_NO_DISPLAY;
    config_  = nullptr;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
