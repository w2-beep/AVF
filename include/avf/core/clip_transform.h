// Per-clip affine transform geometry — the pure math that turns a clip's base
// Layout (dst_rect + aspect-fit) plus its keyframable transform (Scale /
// Translate / Rotation) into a single GL model matrix (ADR-0034).
//
// 剪映/CapCut's basic transform is a SIMILARITY transform: uniform scale +
// rotation + translation, never shear or non-uniform stretch, so a rectangle
// stays a rectangle (merely rotated) and the picture keeps the source aspect
// ratio. Rotation must therefore be computed in an aspect-corrected (pixel)
// space, not raw NDC — on a non-square canvas a raw-NDC rotation would shear the
// picture. That correction is the bug-prone part, so it lives here next to
// fit_clip_viewport, free of GL and host-testable (the layout_rect pattern).
#pragma once

#include <array>

namespace avf {

// One clip's transform on top of its base Layout rect (ADR-0033 channels). All
// identity by default, so a clip with no transform composes to the base fit.
struct ClipTransform {
    float scale        = 1.0f;  // multiplier about the fitted box centre; 1 = fit
    float translate_x  = 0.0f;  // canvas-normalised fraction; 1 = full width, right +
    float translate_y  = 0.0f;  // canvas-normalised fraction; 1 = full height, down +
    float rotation_deg = 0.0f;  // degrees, clockwise +
};

// A column-major 4x4 matrix for `gl_Position = mat * vec4(a_pos, 0, 1)`, where
// a_pos is the full-screen unit quad in NDC ([-1,1] on both axes, y-up).
using Mat4 = std::array<float, 16>;

// Build the per-clip model matrix. Composes: aspect-fit the source (src_w×src_h)
// into the normalised top-left dst_rect on an out_w×out_h canvas (reusing
// fit_clip_viewport) -> scale + rotate about the fitted box centre (rotation in
// pixel-aspect-correct space, so shape is preserved) -> translate in
// canvas-normalised units. Identity transform on a full-screen rect whose aspect
// matches the canvas yields the identity matrix (pre-ADR-0034 behaviour). A rect
// that clamps away returns the identity matrix; the caller gates on visibility
// separately.
[[nodiscard]] Mat4 clip_model_matrix(float dst_x, float dst_y,
                                     float dst_w, float dst_h,
                                     int src_w, int src_h,
                                     int out_w, int out_h,
                                     const ClipTransform& xf) noexcept;

}  // namespace avf
