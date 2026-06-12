# GL utility layer unification

> Source: ADR-0010 (grill discussion: "相同的 GL 操作统一到一起").

## What to build

Extract the duplicated GL plumbing into one shared helper used across the video
stack. Today shader compile/link, FBO creation, render-to-texture, and the
full-screen quad blit are reimplemented in several places (`GlFrameCache`,
`CompositorFbo`, the GL video sink). Consolidate them into a single GL utility so
new effect / compositing code reuses one tested implementation instead of copying
boilerplate.

Pure refactor: no behaviour change, existing preview / compositing output identical.

## Acceptance criteria

- [ ] Shader compile/link, FBO management, and quad blit live in one shared helper.
- [ ] `GlFrameCache`, the Compositor FBO path, and the GL sink use the shared
      helper; the duplicated copies are removed (no dead code).
- [ ] Full regression: multi-track preview, opacity blend, and effects render
      identically to before.

## Blocked by

- None - can start immediately.
