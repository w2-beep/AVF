// Project Resolution — the single composition canvas size both Preview and
// Export honour (ADR-0016).
//
// The canvas size is a project-level property, not something derived from the
// source video: the caller sets it explicitly, and when it doesn't, a fixed
// default is used. Layouts (dst_rect) are normalised against this canvas; Export
// composites at this size and then resamples into the encoder resolution. The
// default lives here so Preview and Export can never disagree on it.
#pragma once

namespace avf {

// Fixed default canvas when the caller has not set a Project Resolution. Portrait
// 720x1280 (a sensible mobile-first default; revisit when callers need another).
inline constexpr int kDefaultProjectWidth  = 720;
inline constexpr int kDefaultProjectHeight = 1280;

struct CanvasSize {
    int width  = 0;
    int height = 0;
};

// Resolve the project canvas: the caller's explicit resolution when BOTH dims
// are positive, otherwise the fixed default. Never fails — a canvas always
// exists, independent of whether any source frame is available.
[[nodiscard]] CanvasSize resolve_project_resolution(int set_w, int set_h) noexcept;

}  // namespace avf
