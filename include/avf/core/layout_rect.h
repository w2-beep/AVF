// Clip Layout geometry — the pure math that turns a normalised per-clip dst_rect
// into a GL pixel viewport (ADR-0024 per-clip dst_rect, ADR-0016 RenderPlan).
//
// A clip's Layout is a normalised rect in [0,1] with a TOP-LEFT origin (the UI /
// CapCut convention). The Compositor executor must clamp a partially off-canvas
// rect, decide whether it covers the whole canvas (a fast full-screen blit), and
// otherwise convert it to a GL `glViewport` — whose origin is BOTTOM-LEFT, so the
// y axis is flipped and the rounding interacts (vy depends on the already-rounded
// vh). That flip + rounding is the bug-prone part and is pure integer/float math,
// so it lives here next to aspect_fit, free of GL, and host-testable (the
// ClipTimeMap pattern). Coordinates are normalised floats; the canvas is pixels.
#pragma once

namespace avf {

// A normalised rect clamped to the canvas. `visible` is false when the rect was
// degenerate or clamped entirely off-canvas (the caller skips the blit).
struct ClampedRect {
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
    bool  visible = false;
};

// Clamp a normalised top-left rect into [0,1] on both axes, shrinking width/
// height as the origin is pushed in. A rect with non-positive extent (before or
// after clamping) comes back with visible=false.
[[nodiscard]] ClampedRect clamp_dst_rect(float x, float y, float w, float h) noexcept;

// True iff the rect covers the entire canvas exactly ({0,0,1,1}). Such a clip
// blits without a viewport change.
[[nodiscard]] bool dst_rect_is_full(float x, float y, float w, float h) noexcept;

// A GL viewport in pixels (origin bottom-left).
struct PixelViewport {
    int x = 0, y = 0, w = 0, h = 0;
};

// Convert a clamped, normalised, top-left rect into a GL pixel viewport against
// an out_w x out_h canvas, flipping the y origin to bottom-left. Reproduces the
// executor's exact rounding: extents round half-up, and the y offset is computed
// from the already-rounded height.
[[nodiscard]] PixelViewport dst_rect_to_viewport(float x, float y, float w, float h,
                                                 int out_w, int out_h) noexcept;

}  // namespace avf
