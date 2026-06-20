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
