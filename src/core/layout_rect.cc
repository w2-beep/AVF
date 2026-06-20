#include "avf/core/layout_rect.h"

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

}  // namespace avf
