// LandmarkSet - the per-frame set of face keypoints (CONTEXT: Landmark Set).
// A pure value type: normalized coordinates (x, y in [0,1] within the frame,
// z the model's relative depth), one entry per model landmark (468, or 478 with
// iris). An empty set means "no face this frame" - Face Effects treat it as a
// pass-through (ADR-0050). Point indices carry fixed face-mesh topology
// semantics.
#pragma once

#include <vector>

namespace avf {

struct Landmark {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

using LandmarkSet = std::vector<Landmark>;

}  // namespace avf