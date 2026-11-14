// face_effect_warp - the forward (point) image warp of the built-in Face
// Effects, used to place the debug overlay mesh on the EFFECT-warped face.
//
// The slim/eye shaders are BACKWARD maps: for each output pixel they pick a
// source pixel to sample. A Landmark Set point is a source position, so to know
// where it lands on screen we need the FORWARD map - the inverse of the shader
// sample. For these two effects the shader multiplies the point's offset from a
// centre by a factor f; the point therefore moves by offset/f. This mirrors the
// exact factors/gates in effect_shaders.h (kFragFaceSlim / kFragFaceEyeEnlarge)
// so the overlay tracks the warp; the two MUST be kept in sync.
//
// Pure value logic (host-testable), operating in the Landmark Set's top-left
// normalized convention (same as the overlay), so no GL flip is involved.
#pragma once

#include "avf/core/face_effect_geometry.h"
#include "avf/core/landmark_set.h"

namespace avf {

enum class FaceWarp { None, Slim, EyeEnlarge };

// Returns `pts` displaced as the given Face Effect warps the image, using the
// top-left-origin geometry (face_effect_geometry(), not the _for_gl variant).
//   strength - the shader's u_strength (0 = pass-through, 1 = default).
//   aspect   - texW/texH of the render (matches the shader's u_aspect), so the
//              vertical gate / eye influence stays geometric on a portrait frame.
// A None effect, invalid geometry, or strength <= 0 returns `pts` unchanged.
LandmarkSet apply_face_effect_warp(const LandmarkSet& pts,
                                   const FaceEffectGeometry& geom,
                                   FaceWarp effect, float strength, float aspect);

}  // namespace avf