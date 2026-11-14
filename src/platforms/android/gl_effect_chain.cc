#include "avf/platforms/android/gl_effect_chain.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>  // GL_TEXTURE_EXTERNAL_OES

#include <cstring>

#include "avf/core/logger.h"
#include "avf/platforms/android/android_gl_video_sink.h"  // GLEffect, builtin_effects()
#include "avf/platforms/android/effect_shaders.h"         // kVertexShader / kFragOES
#include "avf/platforms/android/gl_util.h"                // gl_build_program, gl_set_uniform, kGlFullscreenQuad

namespace avf {
namespace android {

namespace {
const char* const TAG = "avf::android::GLEffectChain";

const GLEffect* find_effect(const std::string& name) noexcept {
    for (const auto& e : builtin_effects()) {
        if (name == e.name) return &e;
    }
    // Face Effects are Capture-only: the editor's effect catalogue has no
    // Landmark Set injection path, so never expose these shader programs there.
    static const std::vector<GLEffect> kCaptureFaceEffects = {
        {"face-slim", kFragFaceSlim, {}},
        {"face-eye-enlarge", kFragFaceEyeEnlarge, {}},
    };
    for (const auto& e : kCaptureFaceEffects) {
        if (name == e.name) return &e;
    }
    return nullptr;
}

void identity_matrix(float* m16) noexcept {
    std::memset(m16, 0, sizeof(float) * 16);
    m16[0] = m16[5] = m16[10] = m16[15] = 1.0f;
}
}  // namespace

GLEffectChain::~GLEffectChain() { teardown(); }

void GLEffectChain::delete_passes() noexcept {
    for (auto& p : passes_) {
        if (p.program) glDeleteProgram(p.program);
    }
    passes_.clear();
}

bool GLEffectChain::ensure_quad() noexcept {
    if (quad_vbo_) return true;
    glGenBuffers(1, &quad_vbo_);
    if (!quad_vbo_) return false;
    glBindBuffer(GL_ARRAY_BUFFER, quad_vbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(kGlFullscreenQuad), kGlFullscreenQuad,
                 GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    return true;
}

bool GLEffectChain::compile(const std::vector<EffectInstance>& effects) noexcept {
    delete_passes();
    if (!ensure_quad()) {
        AVF_ERROR(TAG, "quad init failed");
        return false;
    }

    // Pass 0: OES -> sampler2D copy, so the tail operates on a normal 2D texture.
    {
        Pass p;
        p.program = gl_build_program(kVertexShader, kFragOES);
        if (!p.program) { AVF_ERROR(TAG, "OES root program failed"); return false; }
        p.is_oes = true;
        p.a_pos  = glGetAttribLocation (p.program, "a_pos");
        p.a_uv   = glGetAttribLocation (p.program, "a_uv");
        p.u_tex  = glGetUniformLocation(p.program, "u_tex");
        p.u_xform= glGetUniformLocation(p.program, "u_xform");
        passes_.push_back(std::move(p));
    }

    for (const auto& inst : effects) {
        const GLEffect* e = find_effect(inst.name);
        if (!e) {
            AVF_ERROR(TAG, "unknown effect '%s'", inst.name.c_str());
            delete_passes();
            return false;
        }
        Pass p;
        p.program = gl_build_program(kVertexShader, e->fragment_shader);
        if (!p.program) {
            AVF_ERROR(TAG, "effect '%s' program failed", inst.name.c_str());
            delete_passes();
            return false;
        }
        p.is_oes = false;
        p.a_pos  = glGetAttribLocation (p.program, "a_pos");
        p.a_uv   = glGetAttribLocation (p.program, "a_uv");
        p.u_tex  = glGetUniformLocation(p.program, "u_tex");
        p.u_xform= glGetUniformLocation(p.program, "u_xform");
        p.consumes_face_geometry =
            inst.name == "face-slim" || inst.name == "face-eye-enlarge";
        if (p.consumes_face_geometry) {
            p.u_face_valid = glGetUniformLocation(p.program, "u_face_valid");
            p.u_face_center = glGetUniformLocation(p.program, "u_face_center");
            p.u_face_radius = glGetUniformLocation(p.program, "u_face_radius");
            p.u_left_eye_center =
                glGetUniformLocation(p.program, "u_left_eye_center");
            p.u_right_eye_center =
                glGetUniformLocation(p.program, "u_right_eye_center");
            p.u_aspect = glGetUniformLocation(p.program, "u_aspect");
            p.u_strength = glGetUniformLocation(p.program, "u_strength");
        }
        p.bound_params.reserve(e->params.size());
        for (const auto& d : e->params) {
            BoundParam bp;
            bp.location = glGetUniformLocation(p.program, d.name);
            const auto it = inst.params.find(d.name);
            bp.value = (it != inst.params.end()) ? it->second : d.default_value;
            p.bound_params.push_back(bp);
        }
        passes_.push_back(std::move(p));
    }
    AVF_INFO(TAG, "effect chain compiled: %zu passes", passes_.size());
    return true;
}

void GLEffectChain::resize_fbos(int w, int h) noexcept {
    if (w <= 0 || h <= 0) return;
    if (w == fbo_w_ && h == fbo_h_ && fbo_[0] && fbo_[1]) return;
    fbo_w_ = w;
    fbo_h_ = h;
    for (int i = 0; i < 2; ++i) {
        if (!fbo_[i])     glGenFramebuffers(1, &fbo_[i]);
        if (!fbo_tex_[i]) glGenTextures    (1, &fbo_tex_[i]);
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

uint32_t GLEffectChain::render(uint32_t oes_tex, const float* oes_xform,
                               int w, int h,
                               const FaceEffectGeometry* face_geometry,
                               float face_strength) noexcept {
    if (passes_.empty() || !oes_tex) return 0;
    resize_fbos(w, h);
    if (!fbo_[0] || !fbo_[1]) return 0;

    glBindBuffer(GL_ARRAY_BUFFER, quad_vbo_);
    float identity[16];
    identity_matrix(identity);

    auto draw_pass = [&](const Pass& p, uint32_t in_tex, const float* xform) {
        glUseProgram(p.program);
        glEnableVertexAttribArray(p.a_pos);
        glEnableVertexAttribArray(p.a_uv);
        glVertexAttribPointer(p.a_pos, 2, GL_FLOAT, GL_FALSE, sizeof(float) * 4,
                              (void*)(uintptr_t)0);
        glVertexAttribPointer(p.a_uv, 2, GL_FLOAT, GL_FALSE, sizeof(float) * 4,
                              (void*)(uintptr_t)(sizeof(float) * 2));
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(p.is_oes ? GL_TEXTURE_EXTERNAL_OES : GL_TEXTURE_2D, in_tex);
        if (p.u_tex   >= 0) glUniform1i(p.u_tex, 0);
        if (p.u_xform >= 0) glUniformMatrix4fv(p.u_xform, 1, GL_FALSE, xform);
        if (p.consumes_face_geometry) {
            const bool valid = face_geometry && face_geometry->valid;
            if (p.u_face_valid >= 0) glUniform1i(p.u_face_valid, valid ? 1 : 0);
            if (p.u_strength >= 0) glUniform1f(p.u_strength, face_strength);
            if (p.u_aspect >= 0 && h > 0) {
                glUniform1f(p.u_aspect,
                            static_cast<float>(w) / static_cast<float>(h));
            }
            if (valid) {
                const FaceEffectGeometry gl_geometry =
                    face_effect_geometry_for_gl(*face_geometry);
                if (p.u_face_center >= 0) {
                    glUniform2f(p.u_face_center, gl_geometry.face_center.x,
                                gl_geometry.face_center.y);
                }
                if (p.u_face_radius >= 0) {
                    glUniform1f(p.u_face_radius, gl_geometry.face_radius);
                }
                if (p.u_left_eye_center >= 0) {
                    glUniform2f(p.u_left_eye_center, gl_geometry.left_eye_center.x,
                                gl_geometry.left_eye_center.y);
                }
                if (p.u_right_eye_center >= 0) {
                    glUniform2f(p.u_right_eye_center,
                                gl_geometry.right_eye_center.x,
                                gl_geometry.right_eye_center.y);
                }
            }
        }
        for (const auto& bp : p.bound_params) gl_set_uniform(bp.location, bp.value);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisableVertexAttribArray(p.a_pos);
        glDisableVertexAttribArray(p.a_uv);
    };

    // Root (OES) -> fbo_[0], then each tail pass ping-pongs to the other FBO.
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_[0]);
    glViewport(0, 0, w, h);
    draw_pass(passes_[0], oes_tex, oes_xform ? oes_xform : identity);
    source_tex_ = fbo_tex_[0];

    int cur = 0;
    for (size_t i = 1; i < passes_.size(); ++i) {
        const int next = cur ^ 1;
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_[next]);
        glViewport(0, 0, w, h);
        draw_pass(passes_[i], fbo_tex_[cur], identity);
        cur = next;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    return fbo_tex_[cur];
}

void GLEffectChain::teardown() noexcept {
    delete_passes();
    if (fbo_[0] || fbo_[1]) { glDeleteFramebuffers(2, fbo_); fbo_[0] = fbo_[1] = 0; }
    if (fbo_tex_[0] || fbo_tex_[1]) {
        glDeleteTextures(2, fbo_tex_);
        fbo_tex_[0] = fbo_tex_[1] = 0;
    }
    if (quad_vbo_) { glDeleteBuffers(1, &quad_vbo_); quad_vbo_ = 0; }
    fbo_w_ = fbo_h_ = 0;
    source_tex_ = 0;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__