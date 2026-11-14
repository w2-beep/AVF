// face_landmark_decode - turns a raw face-landmark model output tensor into a
// LandmarkSet in ROI-local normalized coordinates.
//
// Mirrors MediaPipe's TensorsToLandmarksCalculator: the model emits
// `num_landmarks * stride` floats, each landmark a run of `stride` values whose
// first three are (x, y, z) in the model's square-input pixel space. We
// normalize x by the input width, y by the input height, and z by the input
// width (MediaPipe's convention), yielding coordinates in the ROI's local
// [0, 1] frame. Projecting these onto the full camera frame is a separate step
// (`roi_local_to_frame`).
#pragma once

#include "avf/core/landmark_set.h"

namespace avf {

// `raw` holds `count` floats = num_landmarks * stride, stride = count /
// num_landmarks (>= 2). z is 0 when stride < 3.
LandmarkSet decode_face_landmarks(const float* raw, int count, int num_landmarks,
                                  int input_w, int input_h);

}  // namespace avf