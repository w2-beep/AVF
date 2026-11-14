// Face ROI (CONTEXT: Face ROI) - the tracked region of the frame the Landmark
// Detector crops and aligns as the model's input, derived from the previous
// Landmark Set so the detector follows the face without a full-frame scan
// (ADR-0049). Pure geometry, host-testable: the landmark bounding box, expanded
// by a padding factor and (with a known frame aspect) squarified about its
// centre. Expressed in normalized frame coordinates [0,1], top-left origin; NOT
// clamped to the frame (the GPU sampling stage clamps). An empty Landmark Set
// yields an empty rect (w == 0 || h == 0).
#pragma once

#include "avf/core/landmark_set.h"

namespace avf {

// A rectangle in normalized frame coordinates, top-left origin, y-down.
struct NormRect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
};

// The padded ROI around a Landmark Set. `padding` scales the tight bounding box
// about its centre (1.0 = tight, 1.5 = 50% larger). `frame_aspect` (frame
// width/height) squarifies the box to cover a PIXEL-square region about its
// centre so the model gets an undistorted square crop; pass <= 0 to skip
// squarification (return the padded box as-is). Empty set => empty rect.
NormRect face_roi(const LandmarkSet& set, float padding = 1.5f,
                  float frame_aspect = 0.0f);

}  // namespace avf