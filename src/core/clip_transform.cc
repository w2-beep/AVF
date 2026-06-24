#include "avf/core/clip_transform.h"

#include <cmath>

#include "avf/core/layout_rect.h"

namespace avf {

namespace {
constexpr float kPi = 3.14159265358979323846f;
constexpr Mat4 kIdentity{1, 0, 0, 0,
                         0, 1, 0, 0,
                         0, 0, 1, 0,
                         0, 0, 0, 1};
}  // namespace

Mat4 clip_model_matrix(float dst_x, float dst_y, float dst_w, float dst_h,
                       int src_w, int src_h, int out_w, int out_h,
                       const ClipTransform& xf) noexcept {
    if (out_w <= 0 || out_h <= 0) return kIdentity;

    // Base placement: the source aspect-fitted into dst_rect, as a GL pixel
    // viewport (bottom-left, y-up). Reuses the one Layout fit (ADR-0024/0016).
    const FitViewport fv =
        fit_clip_viewport(dst_x, dst_y, dst_w, dst_h, src_w, src_h, out_w, out_h);
    if (!fv.visible) return kIdentity;

    // Fitted box centre + half-extents in NDC (y-up). hx/hy already encode the
    // aspect-fit, so the matrix at identity transform maps the unit quad exactly
    // onto the fitted box (full-screen square -> identity).
    const float cx = 2.0f * (fv.vp.x + fv.vp.w * 0.5f) / out_w - 1.0f;
    const float cy = 2.0f * (fv.vp.y + fv.vp.h * 0.5f) / out_h - 1.0f;
    const float hx = static_cast<float>(fv.vp.w) / out_w;
    const float hy = static_cast<float>(fv.vp.h) / out_h;

    // Rotation in pixel-aspect-correct space: conjugate the rotation by the
    // NDC<->pixel axis scaling (a=out_w/2, b=out_h/2) so a square stays square on
    // a non-square canvas (ADR-0034 #3). theta is negated because rotation_deg is
    // clockwise on screen while NDC is y-up (CCW-positive).
    const float th = -xf.rotation_deg * kPi / 180.0f;
    const float ct = std::cos(th);
    const float st = std::sin(th);
    const float a = out_w * 0.5f;
    const float b = out_h * 0.5f;
    const float s = xf.scale;

    // L = D_back * R(theta) * D_fwd * diag(s*hx, s*hy), where D_fwd=diag(a,b)
    // maps an NDC vector to pixels and D_back its inverse.
    const float L00 = ct * (s * hx);
    const float L01 = -st * (b / a) * (s * hy);
    const float L10 = st * (a / b) * (s * hx);
    const float L11 = ct * (s * hy);

    // Translate in canvas-normalised units: 1.0 == full canvas == 2.0 in NDC;
    // +y is DOWN (Layout convention) -> -y in y-up NDC.
    const float tx = cx + 2.0f * xf.translate_x;
    const float ty = cy - 2.0f * xf.translate_y;

    return Mat4{L00, L10, 0, 0,
                L01, L11, 0, 0,
                0,   0,   1, 0,
                tx,  ty,  0, 1};
}

}  // namespace avf
