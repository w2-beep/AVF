// landmark_coords - pure coordinate mappings that close the detection loop
// (ADR-0049). The landmark model runs on a Face ROI crop and emits points in
// the crop's LOCAL normalized space [0,1]; to drive Face Effects those must be
// mapped back to FULL-FRAME normalized coordinates using the ROI rect they were
// detected in. Host-testable pure functions.
#pragma once

#include "avf/core/face_roi.h"
#include "avf/core/landmark_set.h"

namespace avf {

// Map one landmark from a Face ROI's local [0,1] space to full-frame normalized
// coordinates: frame = roi.xy + local * roi.wh (x, y). z is passed through.
Landmark roi_local_to_frame(const NormRect& roi, const Landmark& local);

}  // namespace avf