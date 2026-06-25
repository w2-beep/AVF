#include "avf/core/layout_rect.h"

#include "avf/core/aspect_fit.h"

namespace avf {

ClampedRect clamp_dst_rect(float x, float y, float w, float h) noexcept {
    ClampedRect r;
    if (w <= 0.0f || h <= 0.0f) return r;  // degenerate before clamping
    if (x < 0.0f) { w += x; x = 0.0f; }
    if (y < 0.0f) { h += y; y = 0.0f; }
    if (x + w > 1.0f) w = 1.0f - x;
    if (y + h > 1.0f) h = 1.0f - y;
    if (w <= 0.0f || h <= 0.0f) return r;  // clamped entirely off-canvas
    r.x = x; r.y = y; r.w = w; r.h = h;
    r.visible = true;
    return r;
}

bool dst_rect_is_full(float x, float y, float w, float h) noexcept {
    return x == 0.0f && y == 0.0f && w == 1.0f && h == 1.0f;
}

PixelViewport dst_rect_to_viewport(float x, float y, float w, float h, int out_w,
                                   int out_h) noexcept {
    PixelViewport vp;
    vp.x = static_cast<int>(x * out_w + 0.5f);
    vp.w = static_cast<int>(w * out_w + 0.5f);
    vp.h = static_cast<int>(h * out_h + 0.5f);
    vp.y = static_cast<int>(out_h - (y * out_h) - vp.h + 0.5f);
    return vp;
}

LayoutRect expand_layout_for_base_rect(LayoutRect layout, float base_x,
                                       float base_y, float base_w, float base_h,
                                       int tex_w, int tex_h) noexcept {
    // Sentinel: the whole texture IS the base rect (decoded video, static text).
    if (base_w <= 0.0f || base_h <= 0.0f) return layout;

    const float tw = static_cast<float>(tex_w);
    const float th = static_cast<float>(tex_h);
    // The base rect occupies base_w×base_h of the texture and must map onto
    // `layout`, so the FULL texture maps to layout scaled by tex/base. The
    // texture origin then shifts so base_x/base_y px land at layout's origin.
    const float rx = tw / base_w;
    const float ry = th / base_h;
    LayoutRect r;
    r.w = layout.w * rx;
    r.h = layout.h * ry;
    r.x = layout.x - (base_x / tw) * r.w;
    r.y = layout.y - (base_y / th) * r.h;
    return r;
}

FitViewport fit_clip_viewport(float x, float y, float w, float h, int src_w,
                              int src_h, int out_w, int out_h) noexcept {
    FitViewport r;
    const ClampedRect rect = clamp_dst_rect(x, y, w, h);
    if (!rect.visible) return r;  // visible = false
    const PixelViewport box =
        dst_rect_to_viewport(rect.x, rect.y, rect.w, rect.h, out_w, out_h);
    const FitRect fit = aspect_fit(src_w, src_h, box.w, box.h);
    r.vp.x   = box.x + fit.x;
    r.vp.y   = box.y + fit.y;
    r.vp.w   = fit.w;
    r.vp.h   = fit.h;
    r.visible = true;
    return r;
}

}  // namespace avf
