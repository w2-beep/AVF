// Built-in Transition Definition shader sources (ADR-0030, gl-transitions
// two-sampler model). Each samples u_from (outgoing picture) + u_to (incoming
// picture) — both rendered to the canvas premultiplied over transparent black
// by the executor — and combines them by u_progress ∈ [0,1] plus any declared
// params. mix()/weighted-sum on premultiplied colour is linear, so these
// reproduce the prior hand-coded blends.
//
// These are pure data (GLSL source strings); the registration table
// (builtin_transitions()) and the executor live in the .cc. Adding a transition
// is a new constant here + one row in that table — no executor change.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

namespace avf {
namespace android {

// Cross-dissolve: linear blend across the whole canvas.
inline constexpr const char* kTxnDissolve = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_from;
uniform sampler2D u_to;
uniform float     u_progress;
void main() {
    frag = mix(texture(u_from, v_uv), texture(u_to, v_uv), u_progress);
}
)";

// Fade through black: outgoing fades out over [0,0.5], incoming in over [0.5,1].
// At p=0.5 both weights are 0 → transparent (lower track / black shows through),
// matching the prior FadeThroughBlack behaviour.
inline constexpr const char* kTxnFade = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_from;
uniform sampler2D u_to;
uniform float     u_progress;
void main() {
    float wf = clamp(1.0 - 2.0 * u_progress, 0.0, 1.0);
    float wt = clamp(2.0 * u_progress - 1.0, 0.0, 1.0);
    frag = texture(u_from, v_uv) * wf + texture(u_to, v_uv) * wt;
}
)";

// Hard wipes: a growing region reveals the incoming over the outgoing. The edge
// expression per direction selects which half-plane shows u_to. NOTE: on this
// device v_uv.y origin is at the BOTTOM, so the up/down edge expressions are the
// reverse of the naive "origin at top" reading: wipe-up sweeps the edge from the
// bottom upward (step on v_uv.y), wipe-down from the top downward (step on
// 1.0 - v_uv.y). Left/right are unaffected by the y flip.
inline constexpr const char* kTxnWipeRight = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_from;
uniform sampler2D u_to;
uniform float     u_progress;
void main() {
    float e = step(v_uv.x, u_progress);
    frag = mix(texture(u_from, v_uv), texture(u_to, v_uv), e);
}
)";

inline constexpr const char* kTxnWipeLeft = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_from;
uniform sampler2D u_to;
uniform float     u_progress;
void main() {
    float e = step(1.0 - v_uv.x, u_progress);
    frag = mix(texture(u_from, v_uv), texture(u_to, v_uv), e);
}
)";

inline constexpr const char* kTxnWipeDown = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_from;
uniform sampler2D u_to;
uniform float     u_progress;
void main() {
    float e = step(1.0 - v_uv.y, u_progress);
    frag = mix(texture(u_from, v_uv), texture(u_to, v_uv), e);
}
)";

inline constexpr const char* kTxnWipeUp = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_from;
uniform sampler2D u_to;
uniform float     u_progress;
void main() {
    float e = step(v_uv.y, u_progress);
    frag = mix(texture(u_from, v_uv), texture(u_to, v_uv), e);
}
)";

// --- gl-transitions imports (test set) -------------------------------------
// Direct ports from https://github.com/gl-transitions/gl-transitions (MIT).
// Translation is mechanical: getFromColor(uv) -> texture(u_from, uv),
// getToColor(uv) -> texture(u_to, uv), progress -> u_progress. gl-transitions
// assume uv origin at bottom-left, which matches this device (see the wipe
// note above), so directional ports keep their original orientation. Each
// authored `uniform` becomes a declared param (defaults in builtin_transitions())
// so the executor binds it with no per-shader code.

// crosswarp (Author: Eke Péter) — both pictures warp toward each other as the
// incoming pushes through. No params.
inline constexpr const char* kTxnCrossWarp = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_from;
uniform sampler2D u_to;
uniform float     u_progress;
void main() {
    float x = u_progress;
    x = smoothstep(0.0, 1.0, x * 2.0 + v_uv.x - 1.0);
    vec4 a = texture(u_from, (v_uv - 0.5) * (1.0 - x) + 0.5);
    vec4 b = texture(u_to,   (v_uv - 0.5) * x + 0.5);
    frag = mix(a, b, x);
}
)";

// directionalwarp (Author: pschroen) — diagonal soft wipe with a warp. Param
// u_direction (default (-1,1)) sets the sweep axis.
inline constexpr const char* kTxnDirectionalWarp = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_from;
uniform sampler2D u_to;
uniform float     u_progress;
uniform vec2      u_direction;
const float smoothness = 0.5;
const vec2  center     = vec2(0.5, 0.5);
void main() {
    vec2 v = normalize(u_direction);
    v /= abs(v.x) + abs(v.y);
    float d = v.x * center.x + v.y * center.y;
    float m = 1.0 - smoothstep(-smoothness, 0.0,
        v.x * v_uv.x + v.y * v_uv.y - (d - 0.5 + u_progress * (1.0 + smoothness)));
    vec4 a = texture(u_from, (v_uv - 0.5) * (1.0 - m) + 0.5);
    vec4 b = texture(u_to,   (v_uv - 0.5) * m + 0.5);
    frag = mix(a, b, m);
}
)";

// wind (Author: gre) — incoming blows in as horizontal streaks. Param u_size
// (default 0.2) controls streak length.
inline constexpr const char* kTxnWind = R"(#version 300 es
precision highp float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_from;
uniform sampler2D u_to;
uniform float     u_progress;
uniform float     u_size;
float rand(vec2 co) {
    return fract(sin(dot(co.xy, vec2(12.9898, 78.233))) * 43758.5453);
}
void main() {
    float r = rand(vec2(0.0, v_uv.y));
    float m = smoothstep(0.0, -u_size,
        v_uv.x * (1.0 - u_size) + u_size * r - (u_progress * (1.0 + u_size)));
    frag = mix(texture(u_from, v_uv), texture(u_to, v_uv), m);
}
)";

// ripple (Author: gre) — outgoing ripples away revealing the incoming. Params
// u_amplitude (100) and u_speed (50).
inline constexpr const char* kTxnRipple = R"(#version 300 es
precision mediump float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_from;
uniform sampler2D u_to;
uniform float     u_progress;
uniform float     u_amplitude;
uniform float     u_speed;
void main() {
    vec2  dir  = v_uv - vec2(0.5);
    float dist = length(dir);
    vec2  off  = dir * (sin(u_progress * dist * u_amplitude
                            - u_progress * u_speed) + 0.5) / 30.0;
    frag = mix(texture(u_from, v_uv + off), texture(u_to, v_uv),
               smoothstep(0.2, 1.0, u_progress));
}
)";

// crosshatch (Author: pthrasher) — incoming revealed via a random hatch growing
// from u_center. Params u_center ((0.5,0.5)), u_threshold (3.0), u_fade_edge (0.1).
inline constexpr const char* kTxnCrossHatch = R"(#version 300 es
precision highp float;
in  vec2 v_uv;
out vec4 frag;
uniform sampler2D u_from;
uniform sampler2D u_to;
uniform float     u_progress;
uniform vec2      u_center;
uniform float     u_threshold;
uniform float     u_fade_edge;
float rand(vec2 co) {
    return fract(sin(dot(co.xy, vec2(12.9898, 78.233))) * 43758.5453);
}
void main() {
    float dist = distance(u_center, v_uv) / u_threshold;
    float r = u_progress - min(rand(vec2(v_uv.y, 0.0)), rand(vec2(0.0, v_uv.x)));
    float m = mix(0.0,
                  mix(step(dist, r), 1.0,
                      smoothstep(1.0 - u_fade_edge, 1.0, u_progress)),
                  step(0.0, u_progress));
    frag = mix(texture(u_from, v_uv), texture(u_to, v_uv), m);
}
)";

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
