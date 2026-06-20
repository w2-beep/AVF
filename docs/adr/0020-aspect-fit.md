---
status: accepted
---

# Video content is aspect-fit (letterboxed) into every output surface

## Context

A frame's pixel dimensions (the *source* aspect) rarely match the surface it is
drawn into:

- **Preview** renders into the on-screen EGL surface, whose size is the view's
  layout (e.g. a 788×1400 portrait phone view) — unrelated to the clip.
- **Export** renders into the encoder input surface, whose size is the requested
  export resolution (e.g. a fixed 720×1280), again unrelated to the clip.

Both paths historically drew a full-screen quad with
`glViewport(0, 0, surface_w, surface_h)`, i.e. they **stretched** the frame to
fill the target. When the aspect ratios differed (a 1920×1080 landscape `.mov`
in a portrait preview, or exported at 720×1280) the picture was visibly
distorted.

The two paths fixed this independently at first, which is exactly the failure
mode we want to avoid: aspect handling diverging per call site, each re-deriving
the same centering arithmetic, each its own bug surface.

## Decision

There is **one** aspect policy and **one** implementation of it:
`avf::aspect_fit(src_w, src_h, dst_w, dst_h)` (`include/avf/core/aspect_fit.h`),
a pure, integer-only, host-tested function returning the largest centered
`FitRect` with the source aspect that fits inside the destination.

The policy is **fit / letterbox**, never stretch and never crop:

- destination relatively wider than source → pillarbox (bars left/right),
- destination relatively taller → letterbox (bars top/bottom),
- equal aspect → fills exactly.

Every site that puts video onto a differently-shaped target clears the whole
target to black, then sets the GL viewport to the `FitRect`:

- `AndroidGLVideoSink::draw_chain_` — preview window (live OES path uses the
  decoder caps size; the external-2D / scrub path uses the presented texture
  size carried by `present_external_2d`).
- `ExportSession::Impl::render_frame` — export encoder surface, fitting the
  composited canvas into the export resolution.

New output surfaces (thumbnails, etc.) MUST go through `aspect_fit` too rather
than re-implementing the math.

## Consequences

- No distortion on any path; mismatched aspects produce clean black bars.
- Aspect handling is decided once and covered by `tests/test_aspect_fit.cc`
  (equal aspect, landscape↔portrait, square, centering, degenerate inputs).
- Because the fit rect is centered, the same `{x,y}` is correct for both
  top-left (UI) and bottom-left (GL viewport) origins — no per-call-site y-flip.
- Crop-to-fill ("cover") is intentionally **not** offered yet. If a future
  project-resolution feature wants fill-with-crop, it extends this one function
  (e.g. an `enum class FitMode { Contain, Cover }`) rather than forking the
  policy across sinks.
- This is about fitting a frame into a surface. Per-clip *Layout* placement
  inside the project canvas (ADR-0016 `dst_rect`) is a separate concern and is
  unchanged.
