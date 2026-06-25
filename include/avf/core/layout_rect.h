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

// A clip's final GL pixel viewport after aspect-fitting. `visible` is false when
// the layout rect clamps away (skip the blit).
struct FitViewport {
    PixelViewport vp;
    bool          visible = false;
};

// A normalised top-left rect [0,1] with NO clamp semantics — distinct from
// ClampedRect, which carries `visible` to mark a rect clamped off-canvas. Used
// for Layout-space rects that are computed BEFORE clamping (clamping happens
// downstream in fit_clip_viewport).
struct LayoutRect {
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
};

// Expand a clip's `layout` so that a sub-rect of its source texture — the
// `base_rect_in_texture` (ADR-0038): the static-content box inside a Text Pass
// texture that ALSO carries per-glyph animation margin — lands exactly on the
// original `layout`, while the surrounding margin overhangs outside Layout
// (clipped only by the canvas, the same freedom ADR-0034 grants whole-clip
// transforms). The returned rect feeds clip_model_matrix unchanged.
//
// `layout` is normalised [0,1]; `base_*` and `tex_*` are texture px. The
// sentinel `base_w <= 0 || base_h <= 0` means "the whole texture IS the base
// rect" (decoded video frames, static text) and returns `layout` unchanged, so
// every non-animated producer collapses to the pre-ADR-0038 blit bit-for-bit.
[[nodiscard]] LayoutRect expand_layout_for_base_rect(
    LayoutRect layout, float base_x, float base_y, float base_w, float base_h,
    int tex_w, int tex_h) noexcept;

// Place a source of size src_w x src_h into the normalised top-left dst_rect on
// an out_w x out_h canvas, PRESERVING the source aspect ratio (letterbox/
// pillarbox centered inside the rect). Composes clamp_dst_rect ->
// dst_rect_to_viewport -> aspect_fit. This is why a full-screen clip is not
// distorted when the canvas (Project Resolution, ADR-0016) differs in aspect
// from the source. src_w/src_h <= 0 fills the rect (legacy stretch). GL
// bottom-left origin.
[[nodiscard]] FitViewport fit_clip_viewport(float x, float y, float w, float h,
                                            int src_w, int src_h,
                                            int out_w, int out_h) noexcept;

}  // namespace avf
