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

// Landmark overlay (Capture debug view): draws the Landmark Set as lines/points
// straight in clip space. a_pos is already NDC (built on the CPU from the
// top-left-origin Landmark Set), so no texture and no transform are involved.
inline constexpr const char* kVertexLandmarkOverlay = R"(#version 300 es
in vec2 a_pos;
uniform float u_point_size;
void main() {
    gl_Position = vec4(a_pos, 0.0, 1.0);
    gl_PointSize = u_point_size;
}
)";

inline constexpr const char* kFragLandmarkOverlay = R"(#version 300 es
precision mediump float;
uniform vec4 u_color;
out vec4 frag;
void main() { frag = u_color; }
)";

// Face Effects receive only the small named projection of the Landmark Set
// that each shader needs. If no face is available, they are exact pass-throughs.
// Slim-face warp. A radial pull toward the nose is wrong: it peaks in a ring
// around the nose (dragging the eyes/cheekbones) and vanishes exactly at the
// jaw contour where slimming should happen. Instead squeeze the cheek/jaw
// contour HORIZONTALLY toward the face midline, gated to the lower face so the
// eyes and forehead stay put. u_aspect (=texW/texH) makes the vertical gate
// geometric on the portrait preview instead of stretched.
inline constexpr const char* kFragFaceSlim = R"(#version 300 es
precision mediump float;
in vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
uniform int   u_face_valid;
uniform vec2  u_face_center;
uniform float u_face_radius;
uniform float u_aspect;
uniform float u_strength;  // 0 = off, 1 = default; scales the inward pull.
void main() {
    if (u_face_valid == 0 || u_face_radius <= 0.0) {
        frag = texture(u_tex, v_uv);
        return;
    }
    float dx = v_uv.x - u_face_center.x;
    // Aspect-correct vertical distance into the same units as the horizontal
    // half-width (u_face_radius), so the mask is a real oval, not stretched.
    float dyc = (v_uv.y - u_face_center.y) / max(u_aspect, 1e-3);
    float nx = dx / u_face_radius;       // ~ +/-1 at the cheek contour
    float ny = dyc / u_face_radius;      // >0 above the nose (eyes), <0 jaw

    // Horizontal falloff: nothing near the midline, strongest at the contour,
    // fading out beyond the face so the background is not dragged in.
    float ax = abs(nx);
    float horiz = smoothstep(0.20, 0.95, ax) * (1.0 - smoothstep(0.95, 1.5, ax));

    // Vertical gate: keep the effect on the cheeks/jaw. Fade out above the
    // cheekbones (toward the eyes) and below the chin.
    float vgate = (1.0 - smoothstep(0.30, 0.75, ny)) * smoothstep(-1.7, -1.2, ny);

    // max ~22% inward pull at the contour at strength 1.0. NOTE: the analytic
    // overlay warp (core face_effect_warp.cc) MUST mirror this factor/gates so
    // the debug mesh lands on the warped face; keep the two in sync.
    float amount = 0.22 * u_strength * horiz * vgate;
    // Sample farther out horizontally so the output contour moves inward.
    vec2 sample_uv = vec2(u_face_center.x + dx * (1.0 + amount), v_uv.y);
    frag = texture(u_tex, clamp(sample_uv, 0.0, 1.0));
}
)";

inline constexpr const char* kFragFaceEyeEnlarge = R"(#version 300 es
precision mediump float;
in vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
uniform int   u_face_valid;
uniform vec2  u_left_eye_center;
uniform vec2  u_right_eye_center;
uniform float u_face_radius;
uniform float u_aspect;
uniform float u_strength;  // 0 = off, 1 = default; scales the magnification.

// Aspect-correct the offset so the influence region is a real circle around the
// eye on the portrait preview, not a vertically stretched ellipse. NOTE: the
// analytic overlay warp (core face_effect_warp.cc) MUST mirror this
// factor/weight so the debug mesh lands on the enlarged eye; keep in sync.
vec2 enlarge_eye(vec2 uv, vec2 centre, float radius, float aspect, float strength) {
    vec2 delta = uv - centre;
    vec2 d = vec2(delta.x, delta.y / max(aspect, 1e-3));
    float dist = length(d);
    float weight = 1.0 - smoothstep(radius * 0.25, radius, dist);
    return centre + delta * (1.0 - 0.28 * strength * weight);
}

void main() {
    if (u_face_valid == 0 || u_face_radius <= 0.0) {
        frag = texture(u_tex, v_uv);
        return;
    }
    float eye_radius = u_face_radius * 0.34;
    vec2 sample_uv = enlarge_eye(v_uv, u_left_eye_center, eye_radius, u_aspect, u_strength);
    sample_uv = enlarge_eye(sample_uv, u_right_eye_center, eye_radius, u_aspect, u_strength);
    frag = texture(u_tex, clamp(sample_uv, 0.0, 1.0));
}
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

// ---------------------------------------------------------------------------
// 剪映-style Effect Segment catalogue (ADR-0046). All sample sampler2D u_tex;
// static ones depend only on pixels + params, time-driven ones also read the
// engine-injected `u_time` (span-relative seconds — the u_progress analogue).
// ---------------------------------------------------------------------------

// 暗角 (vignette): radial darkening toward the frame edges. u_intensity 0 = off,
// 1 = strong. Static.
inline constexpr const char* kFragVignette = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
uniform float     u_intensity;
void main() {
    vec4  c = texture(u_tex, v_uv);
    vec2  d = v_uv - vec2(0.5);
    float r = length(d) * 1.41421356;             // 0 at centre, 1 at corner
    float v = smoothstep(0.75, 0.35, r);          // 1 in centre, 0 at edge
    float k = mix(1.0, v, clamp(u_intensity, 0.0, 1.0));
    frag = vec4(c.rgb * k, c.a);
}
)";

// 模糊 (blur): a small separable-ish 9-tap gaussian in UV space. u_radius is the
// per-tap UV offset (larger = blurrier). No texel-size uniform needed — offsets
// are normalised, so it scales with any Project Resolution. Static.
inline constexpr const char* kFragBlur = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
uniform float     u_radius;
void main() {
    float r = max(u_radius, 0.0);
    vec4 sum = vec4(0.0);
    // 3x3 gaussian kernel (weights sum to 16).
    sum += texture(u_tex, v_uv + vec2(-r, -r)) * 1.0;
    sum += texture(u_tex, v_uv + vec2( 0.0, -r)) * 2.0;
    sum += texture(u_tex, v_uv + vec2( r, -r)) * 1.0;
    sum += texture(u_tex, v_uv + vec2(-r,  0.0)) * 2.0;
    sum += texture(u_tex, v_uv) * 4.0;
    sum += texture(u_tex, v_uv + vec2( r,  0.0)) * 2.0;
    sum += texture(u_tex, v_uv + vec2(-r,  r)) * 1.0;
    sum += texture(u_tex, v_uv + vec2( 0.0,  r)) * 2.0;
    sum += texture(u_tex, v_uv + vec2( r,  r)) * 1.0;
    frag = sum / 16.0;
}
)";

// 锐化 (sharpen): unsharp mask — add back the high-frequency detail (centre minus
// a 4-neighbour blur). u_amount scales the added detail. Static.
inline constexpr const char* kFragSharpen = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
uniform float     u_amount;
void main() {
    float o = 0.0025;
    vec3  c = texture(u_tex, v_uv).rgb;
    vec3  n = texture(u_tex, v_uv + vec2( o, 0.0)).rgb
            + texture(u_tex, v_uv + vec2(-o, 0.0)).rgb
            + texture(u_tex, v_uv + vec2(0.0,  o)).rgb
            + texture(u_tex, v_uv + vec2(0.0, -o)).rgb;
    vec3  high = c - n * 0.25;
    vec3  rgb  = clamp(c + high * max(u_amount, 0.0), 0.0, 1.0);
    frag = vec4(rgb, texture(u_tex, v_uv).a);
}
)";

// 马赛克 (mosaic): quantise UV into u_blocks × u_blocks cells so each cell reads
// one colour. Static. u_blocks larger = finer (less blocky).
inline constexpr const char* kFragMosaic = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
uniform float     u_blocks;
void main() {
    float b = max(u_blocks, 1.0);
    vec2  uv = (floor(v_uv * b) + 0.5) / b;
    frag = texture(u_tex, uv);
}
)";

// 色差 (chromatic aberration / 故障风): sample R and B channels at opposite UV
// offsets so edges fringe. u_amount is the UV split. Static.
inline constexpr const char* kFragChromatic = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
uniform float     u_amount;
void main() {
    vec2 off = vec2(max(u_amount, 0.0), 0.0);
    float r = texture(u_tex, v_uv + off).r;
    float g = texture(u_tex, v_uv).g;
    float b = texture(u_tex, v_uv - off).b;
    float a = texture(u_tex, v_uv).a;
    frag = vec4(r, g, b, a);
}
)";

// 复古 (retro): warm sepia grade + gentle fade (lifted blacks, lowered contrast),
// blended by u_intensity. Static, pure arithmetic — no LUT texture.
inline constexpr const char* kFragRetro = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
uniform float     u_intensity;
void main() {
    vec4 c = texture(u_tex, v_uv);
    float y = dot(c.rgb, vec3(0.299, 0.587, 0.114));
    vec3  sepia = vec3(y) * vec3(1.15, 1.00, 0.80);   // warm tint
    vec3  faded = mix(sepia, vec3(0.08) + sepia * 0.82, 0.35);  // lift + fade
    frag = vec4(mix(c.rgb, faded, clamp(u_intensity, 0.0, 1.0)), c.a);
}
)";

// 频闪 (strobe): brightness pulses as a square wave over time. u_rate = flashes
// per second, u_min = the dark-phase brightness floor. Time-driven (u_time).
inline constexpr const char* kFragStrobe = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
uniform float     u_time;
uniform float     u_rate;
uniform float     u_min;
void main() {
    vec4  c = texture(u_tex, v_uv);
    float phase = fract(u_time * max(u_rate, 0.0));
    float k = (phase < 0.5) ? 1.0 : clamp(u_min, 0.0, 1.0);
    frag = vec4(c.rgb * k, c.a);
}
)";

// 抖动 (shake): displace the sampling UV by time-varying sinusoids so the picture
// jitters. u_amp = UV amplitude, u_freq = oscillations per second. Time-driven.
inline constexpr const char* kFragShake = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
uniform float     u_time;
uniform float     u_amp;
uniform float     u_freq;
void main() {
    float a = max(u_amp, 0.0);
    float f = u_freq * 6.2831853;
    vec2  off = a * vec2(sin(u_time * f), cos(u_time * f * 1.3));
    frag = texture(u_tex, clamp(v_uv + off, 0.0, 1.0));
}
)";

// 心跳 (pulse): zoom the picture in/out about the centre on a sine, like a heartbeat.
// u_amp = scale swing, u_rate = beats per second. Time-driven (u_time).
inline constexpr const char* kFragPulse = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_tex;
uniform float     u_time;
uniform float     u_amp;
uniform float     u_rate;
void main() {
    float s = 1.0 + max(u_amp, 0.0) * sin(u_time * max(u_rate, 0.0) * 6.2831853);
    vec2  uv = (v_uv - vec2(0.5)) / max(s, 0.0001) + vec2(0.5);
    frag = texture(u_tex, clamp(uv, 0.0, 1.0));
}
)";

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
