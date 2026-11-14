#include "avf/core/face_detection.h"

#include <algorithm>
#include <cmath>

#include "avf/core/landmark_set.h"

namespace avf {

namespace {

// BlazeFace short-range SSD anchor parameters (MediaPipe
// face_detection_short_range). With fixed_anchor_size + aspect ratio 1.0 the
// scale only sets box sizes (decoded per-anchor from the regressor), never the
// anchor centres, so only the grid geometry below is needed to place anchors.
constexpr int kInputSide = 128;
constexpr float kAnchorOffset = 0.5f;
constexpr int kStrides[] = {8, 16, 16, 16};
constexpr int kNumLayers = 4;

float sigmoid(float x) {
    // Clamp mirrors MediaPipe's score-clipping to keep exp() well-conditioned.
    x = std::clamp(x, -100.0f, 100.0f);
    return 1.0f / (1.0f + std::exp(-x));
}

}  // namespace

std::vector<FaceAnchor> face_detection_anchors() {
    std::vector<FaceAnchor> anchors;
    int layer = 0;
    while (layer < kNumLayers) {
        // Merge consecutive layers sharing this stride; each contributes one
        // aspect-ratio-1.0 anchor plus one interpolated-scale anchor.
        int anchors_per_cell = 0;
        int last = layer;
        while (last < kNumLayers && kStrides[last] == kStrides[layer]) {
            anchors_per_cell += 2;  // ratio 1.0 + interpolated scale
            ++last;
        }
        const int stride = kStrides[layer];
        const int fm = (kInputSide + stride - 1) / stride;  // ceil
        for (int y = 0; y < fm; ++y) {
            for (int x = 0; x < fm; ++x) {
                const float cx =
                    (static_cast<float>(x) + kAnchorOffset) / static_cast<float>(fm);
                const float cy =
                    (static_cast<float>(y) + kAnchorOffset) / static_cast<float>(fm);
                for (int a = 0; a < anchors_per_cell; ++a) {
                    anchors.push_back(FaceAnchor{cx, cy});
                }
            }
        }
        layer = last;
    }
    return anchors;
}

std::optional<FaceDetection> decode_face_detections(
    const float* regressors, const float* scores,
    const std::vector<FaceAnchor>& anchors, int input_side,
    float score_threshold, int coords_per_anchor) {
    if (regressors == nullptr || scores == nullptr || anchors.empty() ||
        input_side <= 0 || coords_per_anchor < 4) {
        return std::nullopt;
    }

    std::size_t best = 0;
    float best_score = -1.0f;
    for (std::size_t i = 0; i < anchors.size(); ++i) {
        const float s = sigmoid(scores[i]);
        if (s > best_score) {
            best_score = s;
            best = i;
        }
    }
    if (best_score < score_threshold) return std::nullopt;

    const float scale = static_cast<float>(input_side);
    const float* r = regressors + best * static_cast<std::size_t>(coords_per_anchor);
    const float cx = r[0] / scale + anchors[best].cx;
    const float cy = r[1] / scale + anchors[best].cy;
    const float w = r[2] / scale;
    const float h = r[3] / scale;

    FaceDetection det;
    det.box = NormRect{cx - w * 0.5f, cy - h * 0.5f, w, h};
    det.score = best_score;
    return det;
}

NormRect roi_from_detection(const NormRect& box, float padding,
                            float frame_aspect) {
    // Reuse the axis-aligned padding + squarify of face_roi by handing it the
    // box's opposite corners as a two-point set (ADR-0051).
    const LandmarkSet corners{Landmark{box.x, box.y, 0.0f},
                              Landmark{box.x + box.w, box.y + box.h, 0.0f}};
    return face_roi(corners, padding, frame_aspect);
}

}  // namespace avf