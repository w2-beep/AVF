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

// ---- text_base_model_matrix: the glyph stays put while decorations grow ----

// Map the base sub-rect's corners (top-left & bottom-right, in top-down texture
// px) to NDC through `m`. The full texture is the unit quad [-1,1]^2 with the
// texture TOP at +y; a texel (px_x, px_y_topdown) sits at unit coords
// (2*px_x/tex_w - 1, 1 - 2*px_y/tex_h).
struct BaseNdc { std::array<float, 2> tl, br; };
BaseNdc map_base(const Mat4& m, float bx, float by, float bw, float bh,
                 int tex_w, int tex_h) {
    const float lx = 2.0f * bx / tex_w - 1.0f;
    const float rx = 2.0f * (bx + bw) / tex_w - 1.0f;
    const float ty = 1.0f - 2.0f * by / tex_h;            // top edge (y-up)
    const float byy = 1.0f - 2.0f * (by + bh) / tex_h;    // bottom edge
    return {apply(m, lx, ty), apply(m, rx, byy)};
}

// The invariant behind the no-jitter fix (ADR-0038): a glyph whose tight box is
// constant must land at the SAME screen rect regardless of how big its outline /
// shadow / glow inflate the surrounding texture. We fit a 2:1 base box into a
// wide centred band (like a 剪映 text clip) for three decoration sizes — 0px,
// 50px, 137px per side — and require the base box's NDC corners to be identical.
TEST(ClipTransform, TextBaseRectPinnedWhileDecorationsGrow) {
    constexpr int kOut = 1000;
    constexpr float kBaseW = 400.0f, kBaseH = 200.0f;  // tight glyph box (const)
    // 剪映-style band: full width, 0.18 tall, vertically centred.
    constexpr float dx = 0.0f, dy = (1.0f - 0.18f) / 2.0f, dw = 1.0f, dh = 0.18f;

    auto rect_for_inset = [&](float inset) {
        const float bx = inset, by = inset;
        const int tex_w = static_cast<int>(kBaseW + 2 * inset);
        const int tex_h = static_cast<int>(kBaseH + 2 * inset);
        const Mat4 m = text_base_model_matrix(dx, dy, dw, dh, bx, by, kBaseW,
                                              kBaseH, tex_w, tex_h, kOut, kOut, {});
        return map_base(m, bx, by, kBaseW, kBaseH, tex_w, tex_h);
    };

    const BaseNdc ref = rect_for_inset(0.0f);
    for (float inset : {0.0f, 17.0f, 50.0f, 137.0f}) {
        const BaseNdc r = rect_for_inset(inset);
        EXPECT_NEAR(r.tl[0], ref.tl[0], kEps) << "inset=" << inset;
        EXPECT_NEAR(r.tl[1], ref.tl[1], kEps) << "inset=" << inset;
        EXPECT_NEAR(r.br[0], ref.br[0], kEps) << "inset=" << inset;
        EXPECT_NEAR(r.br[1], ref.br[1], kEps) << "inset=" << inset;
    }
}

// With no decorations (base == full texture) the placement must match the plain
// aspect-fit clip_model_matrix, so undecorated text is unchanged. Uses
// evenly-dividing dims so the integer aspect_fit in clip_model_matrix and the
// float fit here agree exactly (otherwise they differ by sub-pixel rounding).
TEST(ClipTransform, TextBaseRectFullTextureMatchesPlainFit) {
    constexpr int kOut = 1000;
    const Mat4 base = text_base_model_matrix(0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f,
                                             500.0f, 1000.0f, 500, 1000, kOut,
                                             kOut, {});
    const Mat4 plain = clip_model_matrix(0.0f, 0.0f, 1.0f, 1.0f, 500, 1000, kOut,
                                         kOut, {});
    for (int i = 0; i < 16; ++i) EXPECT_NEAR(base[i], plain[i], kEps) << "i=" << i;
}

}  // namespace
}  // namespace avf
