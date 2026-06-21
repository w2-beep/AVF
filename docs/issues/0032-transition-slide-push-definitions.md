# 0032 — Slide / Push Transition Definitions

Type: HITL (on-device visual check)

## What to build

Add the net-new transitions that motivated the substrate: `slide-left`,
`slide-right`, `slide-up`, `slide-down` (incoming picture slides in over a static
outgoing) and `push-left`, `push-right`, `push-up`, `push-down` (incoming pushes
outgoing off-screen — both translate in lockstep), each a separate registered name.

These are why the substrate exists: they cannot be a weighted blend or a scissor rect.
On the two-sampler substrate they are a spatial uv offset of `from` / `to` by
`progress`; uv that leaves `[0,1]` returns transparent so the other side / lower
tracks show through. No executor C++ change beyond what 0029 established — each is a
gl-transitions GLSL snippet.

End-to-end: register the slide/push definitions, the demo picker shows them, a
two-clip timeline using each previews and exports correctly.

## Acceptance criteria

- [ ] `slide-{left,right,up,down}` and `push-{left,right,up,down}` are registered
      Transition Definitions, added as pure data + GLSL (no executor C++ change).
- [ ] Slide: incoming slides in over a stationary outgoing; Push: both translate
      together with no gap at the moving seam — verified on-device (HITL).
- [ ] Off-canvas sampling is transparent (no edge smear / clamp artifact).
- [ ] Preview and export match; `test_scenario_matrix` stays green.

## Blocked by

- 0029 (substrate — does not need the wipe port or the old-path deletion)
