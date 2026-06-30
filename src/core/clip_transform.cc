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

namespace {
// Build the model matrix from a FLOAT GL pixel viewport (bottom-left, y-up) plus
// the clip transform. Splitting this out of clip_model_matrix lets the text
// base_rect path feed an exact float viewport (no integer aspect_fit rounding),
// which is what keeps a glyph rock-steady while decorations grow (ADR-0038).
Mat4 model_from_px_viewport(float vx, float vy, float vw, float vh, int out_w,
                            int out_h, const ClipTransform& xf) noexcept {
    // Fitted box centre + half-extents in NDC (y-up). hx/hy already encode the
    // placement, so the matrix at identity transform maps the unit quad exactly
    // onto the box (full-screen square -> identity).
    const float cx = 2.0f * (vx + vw * 0.5f) / out_w - 1.0f;
    const float cy = 2.0f * (vy + vh * 0.5f) / out_h - 1.0f;
    const float hx = vw / out_w;
    const float hy = vh / out_h;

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

    return model_from_px_viewport(static_cast<float>(fv.vp.x),
                                  static_cast<float>(fv.vp.y),
                                  static_cast<float>(fv.vp.w),
                                  static_cast<float>(fv.vp.h), out_w, out_h, xf);
}

Mat4 text_base_model_matrix(float dst_x, float dst_y, float dst_w, float dst_h,
                            float base_x, float base_y, float base_w, float base_h,
                            int tex_w, int tex_h, int out_w, int out_h,
                            const ClipTransform& xf) noexcept {
    if (out_w <= 0 || out_h <= 0) return kIdentity;
    if (base_w <= 0.0f || base_h <= 0.0f || tex_w <= 0 || tex_h <= 0)
        return kIdentity;

    const ClampedRect rect = clamp_dst_rect(dst_x, dst_y, dst_w, dst_h);
    if (!rect.visible) return kIdentity;

    // The dst band as a float GL viewport (bottom-left, y-up). NOTE: we clamp to
    // the canvas for visibility but keep the math in float so growth is smooth.
    const float bw = rect.w * out_w;
    const float bh = rect.h * out_h;
    const float bx = rect.x * out_w;
    const float by = out_h - rect.y * out_h - bh;
    if (bw <= 0.0f || bh <= 0.0f) return kIdentity;

    // Aspect-fit ONLY the base box (the decoration-free glyph box / anim static
    // box) into the band — all float, so the fitted size does not staircase as
    // the surrounding texture grows. Because base_w/base_h are constant while
    // outline/shadow/glow inflate the texture OUTSIDE the base box, this fitted
    // rect (and hence the glyph) stays pinned in place: no jitter (ADR-0038).
    const float src_aspect = base_w / base_h;
    const float box_aspect = bw / bh;
    float lw, lh, lx, ly;
    if (box_aspect > src_aspect) {  // band relatively wider -> match height
        lh = bh;
        lw = bh * src_aspect;
        lx = (bw - lw) * 0.5f;
        ly = 0.0f;
    } else {  // band relatively taller (or equal) -> match width
        lw = bw;
        lh = bw / src_aspect;
        lx = 0.0f;
        ly = (bh - lh) * 0.5f;
    }
    const float scale = lw / base_w;  // px per texel (uniform; == lh/base_h)

    // Lay the FULL texture out around that fitted base box at the same scale. The
    // texture origin shifts so base_x/base_y px land on the fitted box; base_y is
    // top-down within the texture, so the texels BELOW the base box (toward the
    // GL -y / texture bottom) number tex_h-(base_y+base_h).
    const float fw = tex_w * scale;
    const float fh = tex_h * scale;
    const float fx = bx + lx - base_x * scale;
    const float fy =
        (by + ly) - (static_cast<float>(tex_h) - (base_y + base_h)) * scale;

    return model_from_px_viewport(fx, fy, fw, fh, out_w, out_h, xf);
}

}  // namespace avf
