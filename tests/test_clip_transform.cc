#include "avf/core/clip_transform.h"

#include <gtest/gtest.h>

#include <array>

namespace avf {
namespace {

// Apply a column-major Mat4 to a 2-D quad corner (z=0, w=1), returning (x, y).
std::array<float, 2> apply(const Mat4& m, float qx, float qy) {
    return {m[0] * qx + m[4] * qy + m[12],
            m[1] * qx + m[5] * qy + m[13]};
}

constexpr float kEps = 1e-4f;

// Full-screen rect, square source into square canvas, identity transform -> the
// quad is unchanged (pre-ADR-0034 full-screen behaviour).
TEST(ClipTransform, IdentityIsFullScreen) {
    const Mat4 m = clip_model_matrix(0, 0, 1, 1, 100, 100, 100, 100, {});
    auto tr = apply(m, 1, 1);
    EXPECT_NEAR(tr[0], 1.0f, kEps);
    EXPECT_NEAR(tr[1], 1.0f, kEps);
    auto bl = apply(m, -1, -1);
    EXPECT_NEAR(bl[0], -1.0f, kEps);
    EXPECT_NEAR(bl[1], -1.0f, kEps);
}

// Uniform scale shrinks about the centre: the top-right corner halves toward 0.
TEST(ClipTransform, ScaleAboutCentre) {
    ClipTransform xf;
    xf.scale = 0.5f;
    const Mat4 m = clip_model_matrix(0, 0, 1, 1, 100, 100, 100, 100, xf);
    auto tr = apply(m, 1, 1);
    EXPECT_NEAR(tr[0], 0.5f, kEps);
    EXPECT_NEAR(tr[1], 0.5f, kEps);
    auto c = apply(m, 0, 0);  // centre stays put
    EXPECT_NEAR(c[0], 0.0f, kEps);
    EXPECT_NEAR(c[1], 0.0f, kEps);
}

// translate_x = 0.5 shifts the centre right by half the canvas (+1.0 NDC).
TEST(ClipTransform, TranslateXRightPositive) {
    ClipTransform xf;
    xf.translate_x = 0.5f;
    const Mat4 m = clip_model_matrix(0, 0, 1, 1, 100, 100, 100, 100, xf);
    auto c = apply(m, 0, 0);
    EXPECT_NEAR(c[0], 1.0f, kEps);
    EXPECT_NEAR(c[1], 0.0f, kEps);
}

// translate_y = 0.5 is DOWN (Layout top-left convention) -> -1.0 in y-up NDC.
TEST(ClipTransform, TranslateYDownPositive) {
    ClipTransform xf;
    xf.translate_y = 0.5f;
    const Mat4 m = clip_model_matrix(0, 0, 1, 1, 100, 100, 100, 100, xf);
    auto c = apply(m, 0, 0);
    EXPECT_NEAR(c[0], 0.0f, kEps);
    EXPECT_NEAR(c[1], -1.0f, kEps);
}

// 90 degrees CLOCKWISE on a square canvas: NDC top-right (1,1) -> bottom-right
// (1,-1); top-left (-1,1) -> top-right (1,1).
TEST(ClipTransform, Rotate90ClockwiseSquare) {
    ClipTransform xf;
    xf.rotation_deg = 90.0f;
    const Mat4 m = clip_model_matrix(0, 0, 1, 1, 100, 100, 100, 100, xf);
    auto tr = apply(m, 1, 1);
    EXPECT_NEAR(tr[0], 1.0f, kEps);
    EXPECT_NEAR(tr[1], -1.0f, kEps);
    auto tl = apply(m, -1, 1);
    EXPECT_NEAR(tl[0], 1.0f, kEps);
    EXPECT_NEAR(tl[1], 1.0f, kEps);
}

// Rotation stays RIGID on a NON-square canvas (the shape-preserving invariant):
// a square source fitted into a 100x200 portrait canvas is a 100x100px box; a
// 90-degree rotation must keep both half-extents at 50px. In NDC that means the
// right-edge midpoint (1,0) -> (0,-0.5) and top-edge midpoint (0,1) -> (1.0,0).
// A raw-NDC rotation (no aspect correction) would instead send (1,0) to (0,-1).
TEST(ClipTransform, Rotate90RigidOnNonSquareCanvas) {
    ClipTransform xf;
    xf.rotation_deg = 90.0f;
    const Mat4 m = clip_model_matrix(0, 0, 1, 1, 100, 100, 100, 200, xf);
    auto right = apply(m, 1, 0);
    EXPECT_NEAR(right[0], 0.0f, kEps);
    EXPECT_NEAR(right[1], -0.5f, kEps);
    auto top = apply(m, 0, 1);
    EXPECT_NEAR(top[0], 1.0f, kEps);
    EXPECT_NEAR(top[1], 0.0f, kEps);
}

}  // namespace
}  // namespace avf
