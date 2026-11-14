// face_detection - the DETECT-mode "graph glue" for the Landmark Detector
// (ADR-0049, ADR-0051). Pure, host-testable core: generate the BlazeFace
// short-range SSD anchors, decode the model's raw per-anchor output into the
// single best face box (lean argmax path, no NMS), and expand that box into a
// Face ROI crop for the landmark model. The model itself runs at the platform
// edge (FaceDetector); everything here is value logic.
#pragma once

#include <cstddef>
#include <optional>
#include <vector>

#include "avf/core/face_roi.h"  // NormRect

namespace avf {

// One SSD anchor centre in normalized input coordinates [0,1]. BlazeFace
// short-range uses fixed unit-size anchors, so only the centre is needed to
// decode a box; width/height are implicitly 1.0.
struct FaceAnchor {
    float cx = 0.0f;
    float cy = 0.0f;
};

// A detected face: its box in normalized frame coordinates (top-left origin,
// y-down, NOT clamped) and the sigmoid confidence in [0,1].
struct FaceDetection {
    NormRect box{};
    float score = 0.0f;
};

// SSD anchors for MediaPipe BlazeFace short-range (128x128 input): 4 layers at
// strides [8,16,16,16] with aspect ratio 1.0 and an interpolated scale anchor,
// merged by stride into 512 (16x16x2) + 384 (8x8x6) = 896 anchors. Pure data.
std::vector<FaceAnchor> face_detection_anchors();

// Decode BlazeFace raw outputs into the single highest-scoring face (ADR-0051
// lean path). `regressors` holds `anchors.size() * coords_per_anchor` floats
// whose first four per anchor are (dx, dy, w, h) in input-pixel space
// (reverse_output_order convention). `scores` holds `anchors.size()` raw logits.
// Boxes are decoded relative to their anchor and normalized by `input_side`.
// Returns the argmax detection whose sigmoid score >= `score_threshold`, or
// std::nullopt if none pass / inputs are invalid.
std::optional<FaceDetection> decode_face_detections(
    const float* regressors, const float* scores,
    const std::vector<FaceAnchor>& anchors, int input_side,
    float score_threshold = 0.5f, int coords_per_anchor = 16);

// Expand a detection box into a Face ROI crop: pad about its centre and (given a
// positive frame aspect) squarify to a pixel-square, reusing the axis-aligned
// `face_roi` convention (rotation deferred, ADR-0051). `padding` scales the box
// (1.0 = tight); `frame_aspect` (width/height) squarifies, pass <= 0 to skip.
NormRect roi_from_detection(const NormRect& box, float padding = 1.5f,
                            float frame_aspect = 0.0f);

}  // namespace avf