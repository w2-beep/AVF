#include "avf/core/text_fill.h"

#include <algorithm>
#include <cmath>

namespace avf {

GradientAxis resolve_gradient_axis(float angle_deg, float block_w,
                                   float block_h) {
    constexpr float kPi = 3.14159265358979323846f;
    const float rad = angle_deg * kPi / 180.0f;
    const float dx  = std::cos(rad);
    const float dy  = std::sin(rad);

    const float w = block_w > 0.0f ? block_w : 0.0f;
    const float h = block_h > 0.0f ? block_h : 0.0f;

    // Project the block's bounding box onto the direction: the span is the t
    // range, and the projection-minimising corner is the t=0 reference.
    const float length = w * std::fabs(dx) + h * std::fabs(dy);

    GradientAxis a;
    a.dir_x  = dx;
    a.dir_y  = dy;
    a.origin = w * std::min(dx, 0.0f) + h * std::min(dy, 0.0f);
    a.length = length > 0.0f ? length : 1.0f;
    return a;
}

GradientFill resolve_gradient_fill(const std::vector<GradientStopU32>& stops) {
    GradientFill f;
    if (stops.size() < 2) return f;  // < 2 stops = solid fill (caller's colour)

    std::vector<GradientStopU32> sorted = stops;
    std::sort(sorted.begin(), sorted.end(),
              [](const GradientStopU32& a, const GradientStopU32& b) {
                  return a.position < b.position;
              });

    f.active = true;
    f.count  = std::min(static_cast<int>(sorted.size()), kMaxGradientStops);
    for (int i = 0; i < f.count; ++i) {
        f.position[i] = std::clamp(sorted[i].position, 0.0f, 1.0f);
        const std::uint32_t c = sorted[i].rgba;
        f.color[i * 4 + 0] = ((c >> 24) & 0xFFu) / 255.0f;
        f.color[i * 4 + 1] = ((c >> 16) & 0xFFu) / 255.0f;
        f.color[i * 4 + 2] = ((c >> 8) & 0xFFu) / 255.0f;
        f.color[i * 4 + 3] = (c & 0xFFu) / 255.0f;
    }
    return f;
}

}  // namespace avf
