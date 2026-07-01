#include "avf/core/image_rgba_ops.h"

#include <cstdint>

namespace avf {

void premultiply_rgba8_inplace(unsigned char* px, int w, int h) noexcept {
    if (!px || w <= 0 || h <= 0) return;
    const int64_t n = static_cast<int64_t>(w) * h;
    for (int64_t i = 0; i < n; ++i) {
        unsigned char* p = px + i * 4;
        const unsigned a = p[3];
        if (a == 255) continue;
        p[0] = static_cast<unsigned char>((p[0] * a + 127) / 255);
        p[1] = static_cast<unsigned char>((p[1] * a + 127) / 255);
        p[2] = static_cast<unsigned char>((p[2] * a + 127) / 255);
    }
}

std::vector<unsigned char> halve_rgba8_box(const unsigned char* src, int w, int h,
                                           int& out_w, int& out_h) {
    if (!src || w <= 0 || h <= 0) {
        out_w = 0;
        out_h = 0;
        return {};
    }
    out_w = w > 1 ? w / 2 : 1;
    out_h = h > 1 ? h / 2 : 1;
    std::vector<unsigned char> dst(static_cast<size_t>(out_w) * out_h * 4);
    for (int y = 0; y < out_h; ++y) {
        const int sy0 = y * 2;
        const int sy1 = (sy0 + 1 < h) ? sy0 + 1 : sy0;
        for (int x = 0; x < out_w; ++x) {
            const int sx0 = x * 2;
            const int sx1 = (sx0 + 1 < w) ? sx0 + 1 : sx0;
            const unsigned char* a = src + (static_cast<size_t>(sy0) * w + sx0) * 4;
            const unsigned char* b = src + (static_cast<size_t>(sy0) * w + sx1) * 4;
            const unsigned char* c = src + (static_cast<size_t>(sy1) * w + sx0) * 4;
            const unsigned char* d = src + (static_cast<size_t>(sy1) * w + sx1) * 4;
            unsigned char* o = dst.data() + (static_cast<size_t>(y) * out_w + x) * 4;
            for (int k = 0; k < 4; ++k) {
                o[k] = static_cast<unsigned char>((a[k] + b[k] + c[k] + d[k] + 2) / 4);
            }
        }
    }
    return dst;
}

}  // namespace avf
