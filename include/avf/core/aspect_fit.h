// Aspect-preserving fit — the single source of truth for "draw video content
// into a differently-shaped surface without distorting it".
//
// Every place AVF puts a video frame onto a target of a different shape must use
// this so behaviour is identical across paths: the editor preview window, the
// export encoder surface, and (future) thumbnails. Picking the policy once, in
// one tested function, is the whole point — see docs/adr/0020-aspect-fit.md.
#pragma once

namespace avf {

// A destination sub-rectangle in destination pixels. The area OUTSIDE this rect
// is the letterbox/pillarbox bars the caller should clear (typically black).
struct FitRect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

// Largest rectangle with the source aspect ratio (src_w:src_h) that fits inside
// dst_w × dst_h, centered:
//   - destination relatively WIDER than source -> pillarbox (bars left/right)
//   - destination relatively TALLER than source -> letterbox (bars top/bottom)
//   - equal aspect -> fills the destination exactly.
//
// The result is origin-agnostic: because the rect is centered, the same {x,y}
// is correct for both top-left (UI) and bottom-left (GL viewport) conventions.
//
// Degenerate inputs (any dimension <= 0) return the full destination rect so
// callers never divide by zero or emit an empty viewport.
[[nodiscard]] FitRect aspect_fit(int src_w, int src_h,
                                 int dst_w, int dst_h) noexcept;

}  // namespace avf
