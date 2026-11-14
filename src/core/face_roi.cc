#include "avf/core/face_roi.h"

#include <algorithm>

namespace avf {

NormRect face_roi(const LandmarkSet& set, float padding, float frame_aspect) {
    if (set.empty()) return {};

    float min_x = set[0].x, max_x = set[0].x;
    float min_y = set[0].y, max_y = set[0].y;
    for (const Landmark& p : set) {
        min_x = std::min(min_x, p.x);
        max_x = std::max(max_x, p.x);
        min_y = std::min(min_y, p.y);
        max_y = std::max(max_y, p.y);
    }
    const float cx = (min_x + max_x) * 0.5f;
    const float cy = (min_y + max_y) * 0.5f;
    float w = (max_x - min_x) * padding;
    float h = (max_y - min_y) * padding;

    // Squarify to a pixel-square about the centre: the larger pixel extent
    // (w*W vs h*H, with aspect = W/H) governs both sides.
    if (frame_aspect > 0.0f) {
        const float sq_w = std::max(w, h / frame_aspect);
        const float sq_h = std::max(w * frame_aspect, h);
        w = sq_w;
        h = sq_h;
    }
    return NormRect{cx - w * 0.5f, cy - h * 0.5f, w, h};
}

}  // namespace avf