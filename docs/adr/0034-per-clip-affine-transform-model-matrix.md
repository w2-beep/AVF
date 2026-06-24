# Per-clip affine transform via a model matrix (Layout → scale/rotate/translate)

Status: accepted (implemented)

## Context

A clip's on-screen placement was a normalised destination rectangle (`dst_rect`,
the *Layout*, ADR-0024): the source is aspect-fitted into that rect and drawn by
pointing `glViewport` at the corresponding pixel sub-rect, then rendering a fixed
full-screen quad. That covers position + size for static PIP, but **a viewport is
an axis-aligned rectangle — it cannot rotate**. Aligning with 剪映/CapCut's basic
transform (缩放 / 位置 / 旋转, all keyframable — ADR-0033) therefore needs a real
2-D transform, not a viewport.

## Decision

**Retire viewport-rectangle placement for the per-clip composite blit; bake the
whole placement into a per-clip model matrix applied to the quad's vertices, and
draw into the full-canvas viewport.** A new pure-core function composes the
matrix; the Compositor just uploads it and draws.

0. **Shape-preserving (similarity transform) is an invariant.** Like 剪映, the
   transform is uniform-scale + rotation + translation only — never shear or
   non-uniform stretch. The picture keeps the source's own aspect ratio and a
   rectangle stays a rectangle (merely rotated). Decisions #1–#3 exist to hold
   this invariant; separate X/Y scale would break it and is deliberately out.

1. **One matrix, computed in pure core.** A new `clip_model_matrix` core function
   (in the `clip_transform` module) takes `dst_rect` + source dims + canvas dims +
   the four resolved transform scalars (`scale`, `translate_x`, `translate_y`,
   `rotation_deg`) and returns an NDC model matrix for the unit quad. The aspect-fit math from `layout_rect`
   (`fit_clip_viewport`) is reused — its output is reframed from a pixel viewport
   to a transform. This is the bug-prone geometry, so it lives in host-testable
   core next to the existing Layout math (the `ClipTimeMap`/`layout_rect`
   pattern).

2. **Composition order: fit → scale → rotate → translate, scale/rotate about the
   fitted box centre.** The source is first aspect-fitted into `dst_rect` (the
   base position+size), then uniformly scaled and rotated about that box's centre
   (in-place zoom/spin, matching 剪映 intuition), then translated. `dst_rect`
   degrades to the *base* placement; the transform is layered on top.

3. **Rotation is computed in an aspect-corrected (pixel) space, not raw NDC.** NDC
   is `[-1,1]` on both axes but the canvas is non-square, so rotating raw NDC
   would shear the picture (a square would stop looking square). The core rotates
   in a pixel-aspect-correct space and converts back, so rotation is rigid on any
   Project Resolution.

4. **Clipped by the canvas only, not by `dst_rect`.** With a full-canvas viewport
   the transformed picture spills out of its original Layout rect and is clipped
   only at the canvas edge — 剪映's behaviour (transform moves content across the
   whole canvas). `dst_rect` is no longer a hard mask. Nothing in the codebase
   relied on it as a mask.

5. **Shader gains one uniform.** The composite vertex shader becomes
   `gl_Position = u_model * vec4(a_pos, 0, 1);` (identity `u_model` =
   pre-change full-screen behaviour). Only the per-clip composite blit and the
   transition two-clip composite use a non-identity matrix; the full-screen
   effect / canvas→canvas passes keep identity.

## Consequences

- **`dst_rect_to_viewport` / `fit_clip_viewport` are no longer the placement path
  for the per-clip blit** (they may stay for any remaining viewport callers, but
  composite placement now goes through `clip_model_matrix`). The aspect-fit ratio
  math is shared, so Preview and Export stay pixel-identical by construction.

- **Backward compatible at identity.** `scale=1, tx=0, ty=0, rot=0` with a
  full-screen `dst_rect` yields the identity matrix and the same output as before.

- **Enables ADR-0033's transform channels.** The four resolved transform scalars
  this matrix consumes are exactly what `synthesise_render_plan` produces per
  frame from the Property Curves, so keyframed scale/translate/rotation falls out
  with no extra geometry path.

- **Rotation/large scale can show canvas background outside the picture.** That is
  intended (free transform); lower tracks / black show through as in 剪映.
