// Built-in Effect Definition shader sources for AndroidGLVideoSink — the shared
// vertex shader plus the single-sampler fragment passes (CONTEXT.md: Effect
// Definition). Each fragment pass samples u_tex (sampler2D, or samplerExternalOES
// for the OES root) and writes frag, optionally driven by declared params (e.g.
// grayscale's u_intensity, issue 0019 / ADR-0012).
//
// These are pure data (GLSL source strings); the registration table
// (builtin_effects()) and the compile/draw machinery live in the .cc. Adding an
// effect is a new constant here + one row in that table.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

namespace avf {
namespace android {

// Shared vertex shader for every vsink pass. u_xform is the 4x4 SurfaceTexture
// transform for the OES root pass; identity for all sampler2D passes (passed
// from C++).
inline constexpr const char* kVertexShader = R"(#version 300 es
in vec2 a_pos;
in vec2 a_uv;
out vec2 v_uv;
uniform mat4 u_xform;
void main() {
    gl_Position = vec4(a_pos, 0.0, 1.0);
    // u_xform is the 4x4 SurfaceTexture transform; multiply against (uv,0,1).
    // For non-OES passes u_xform is identity (we pass identity from C++).
    vec4 t = u_xform * vec4(a_uv, 0.0, 1.0);
    v_uv = t.xy;
}
)";

// OES → sampler2D copy (always pass 0).
inline constexpr const char* kFragOES = R"(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform samplerExternalOES u_tex;
void main() { frag = texture(u_tex, v_uv); }
)";

inline constexpr const char* kFragPassthrough = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
void main() { frag = texture(u_tex, v_uv); }
)";

// Adjustable-intensity grayscale (issue 0019, ADR-0012). u_intensity is the
// definition's only parameter; its default is 1.0 so historical callers
// passing just "grayscale" with no params get the original full-strength
// effect. Intensity 0.0 is a pass-through; values in between desaturate
// proportionally.
inline constexpr const char* kFragGrayscale = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
uniform float     u_intensity;
void main() {
    vec4  c = texture(u_tex, v_uv);
    float y = dot(c.rgb, vec3(0.2126, 0.7152, 0.0722));
    vec3  g = vec3(y);
    frag = vec4(mix(c.rgb, g, clamp(u_intensity, 0.0, 1.0)), c.a);
}
)";

inline constexpr const char* kFragInvert = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
void main() {
    vec4 c = texture(u_tex, v_uv);
    frag = vec4(1.0 - c.rgb, c.a);
}
)";

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
