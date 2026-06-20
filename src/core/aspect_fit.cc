#include "avf/core/aspect_fit.h"

namespace avf {

FitRect aspect_fit(int src_w, int src_h, int dst_w, int dst_h) noexcept {
    if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) {
        return FitRect{0, 0, dst_w > 0 ? dst_w : 0, dst_h > 0 ? dst_h : 0};
    }

    // Compare destination aspect vs source aspect by cross-multiplication, so we
    // stay in integers (no float rounding):
    //   dst_w/dst_h  >  src_w/src_h   <=>   dst_w*src_h  >  dst_h*src_w
    const long long cross =
        static_cast<long long>(dst_w) * src_h -
        static_cast<long long>(dst_h) * src_w;

    FitRect r;
    if (cross > 0) {
        // Destination relatively wider -> match height, bars left/right.
        r.h = dst_h;
        r.w = static_cast<int>(static_cast<long long>(dst_h) * src_w / src_h);
        r.x = (dst_w - r.w) / 2;
        r.y = 0;
    } else {
        // Destination relatively taller (or equal) -> match width, bars top/bottom.
        r.w = dst_w;
        r.h = static_cast<int>(static_cast<long long>(dst_w) * src_h / src_w);
        r.x = 0;
        r.y = (dst_h - r.h) / 2;
    }
    return r;
}

}  // namespace avf
