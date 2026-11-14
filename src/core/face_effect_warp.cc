#include "avf/core/face_effect_warp.h"

#include <algorithm>
#include <cmath>

namespace avf {

namespace {

// GLSL smoothstep: 0 below edge0, 1 above edge1, hermite in between.
float smoothstep(float edge0, float edge1, float x) {
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// Slim: horizontal squeeze toward the face midline, gated to the lower face.
// Mirrors kFragFaceSlim. `ny` uses the GL (bottom-left) sign convention the
// shader gate was tuned in: ny > 0 toward the eyes, < 0 toward the jaw. In the
// top-left Landmark Set that is -(y - cy), hence the negation below.
Landmark slim_point(const Landmark& p, const FaceEffectGeometry& g,
                    float strength, float aspect) {
    const float radius = g.face_radius;
    const float dx = p.x - g.face_center.x;
    const float nx = dx / radius;
    const float ny = -(p.y - g.face_center.y) / (std::max(aspect, 1e-3f) * radius);

    const float ax = std::fabs(nx);
    const float horiz =
        smoothstep(0.20f, 0.95f, ax) * (1.0f - smoothstep(0.95f, 1.5f, ax));
    const float vgate =
        (1.0f - smoothstep(0.30f, 0.75f, ny)) * smoothstep(-1.7f, -1.2f, ny);
    const float amount = 0.22f * strength * horiz * vgate;

    Landmark out = p;
    out.x = g.face_center.x + dx / (1.0f + amount);  // forward = inverse of *(1+amount)
    return out;
}

// Eye enlarge: push points away from an eye centre so the eye appears bigger.
// Mirrors enlarge_eye() in kFragFaceEyeEnlarge (forward = inverse of *(1-k*w)).
Landmark eye_point(const Landmark& p, const Landmark& centre, float eye_radius,
                   float strength, float aspect) {
    const float dx = p.x - centre.x;
    const float dy = p.y - centre.y;
    const float dcy = dy / std::max(aspect, 1e-3f);
    const float dist = std::sqrt(dx * dx + dcy * dcy);
    const float weight = 1.0f - smoothstep(eye_radius * 0.25f, eye_radius, dist);
    const float f = 1.0f - 0.28f * strength * weight;
    if (f <= 1e-3f) return p;  // guard: never divide through ~0

    Landmark out = p;
    out.x = centre.x + dx / f;
    out.y = centre.y + dy / f;
    return out;
}

}  // namespace

LandmarkSet apply_face_effect_warp(const LandmarkSet& pts,
                                   const FaceEffectGeometry& geom,
                                   FaceWarp effect, float strength,
                                   float aspect) {
    if (effect == FaceWarp::None || !geom.valid || strength <= 0.0f ||
        geom.face_radius <= 0.0f) {
        return pts;
    }

    LandmarkSet out;
    out.reserve(pts.size());
    if (effect == FaceWarp::Slim) {
        for (const auto& p : pts) out.push_back(slim_point(p, geom, strength, aspect));
    } else {  // EyeEnlarge - same eye_radius the shader uses.
        const float eye_radius = geom.face_radius * 0.34f;
        for (const auto& p : pts) {
            Landmark q = eye_point(p, geom.left_eye_center, eye_radius, strength, aspect);
            q = eye_point(q, geom.right_eye_center, eye_radius, strength, aspect);
            out.push_back(q);
        }
    }
    return out;
}

}  // namespace avf