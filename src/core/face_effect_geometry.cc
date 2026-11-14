#include "avf/core/face_effect_geometry.h"

#include <cmath>

namespace avf {
namespace {

constexpr std::size_t kNoseTip = 1;
constexpr std::size_t kLeftEyeOuter = 33;
constexpr std::size_t kLeftEyeInner = 133;
constexpr std::size_t kRightEyeInner = 362;
constexpr std::size_t kRightEyeOuter = 263;
constexpr std::size_t kLeftCheek = 234;
constexpr std::size_t kRightCheek = 454;

Landmark midpoint(const Landmark& a, const Landmark& b) {
    return {(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f, (a.z + b.z) * 0.5f};
}

}  // namespace

FaceEffectGeometry face_effect_geometry(const LandmarkSet& set) {
    if (set.size() <= kRightCheek) return {};

    FaceEffectGeometry result;
    result.face_center = set[kNoseTip];
    result.left_eye_center = midpoint(set[kLeftEyeOuter], set[kLeftEyeInner]);
    result.right_eye_center = midpoint(set[kRightEyeInner], set[kRightEyeOuter]);

    const float dx = set[kRightCheek].x - set[kLeftCheek].x;
    const float dy = set[kRightCheek].y - set[kLeftCheek].y;
    result.face_radius = std::sqrt(dx * dx + dy * dy) * 0.5f;
    result.valid = result.face_radius > 0.0f;
    return result;
}

FaceEffectGeometry face_effect_geometry_for_gl(const FaceEffectGeometry& geometry) {
    FaceEffectGeometry gl = geometry;
    gl.face_center.y = 1.0f - gl.face_center.y;
    gl.left_eye_center.y = 1.0f - gl.left_eye_center.y;
    gl.right_eye_center.y = 1.0f - gl.right_eye_center.y;
    return gl;
}

}  // namespace avf