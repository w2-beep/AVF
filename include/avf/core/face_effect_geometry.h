// Face Effect Geometry - the small, named subset of a Landmark Set consumed by
// the built-in slim-face and eye-enlarge shaders. Keeping this projection in
// core makes the face-mesh index contract explicit and host-testable.
#pragma once

#include "avf/core/landmark_set.h"

namespace avf {

struct FaceEffectGeometry {
    bool     valid = false;
    Landmark face_center{};
    Landmark left_eye_center{};
    Landmark right_eye_center{};
    float    face_radius = 0.0f;
};

// Resolves the fixed face-mesh points needed by the built-in Face Effects.
// An empty or incomplete Landmark Set produces {valid=false}, which callers
// render as a pass-through (ADR-0050).
FaceEffectGeometry face_effect_geometry(const LandmarkSet& set);

// Converts the top-left-origin Landmark Set convention to OpenGL texture UVs
// (bottom-left origin) at the one boundary where Face Effect shaders consume it.
FaceEffectGeometry face_effect_geometry_for_gl(const FaceEffectGeometry& geometry);

}  // namespace avf