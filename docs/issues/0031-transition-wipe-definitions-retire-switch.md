# 0031 — Port the four wipes to Transition Definitions; delete the old switch/scissor path

Status: FOLDED INTO 0029 — the old `switch`/`glScissor` path cannot outlive the
`TransitionKind` enum, so the four `wipe-*` definitions and the deletion of the old
path both happened in 0029. Kept for history; nothing to build here.

Type: HITL (on-device parity is eye-verified)

## What to build

Port all four wipes to gl-transitions Definitions (`wipe-right`, `wipe-left`,
`wipe-up`, `wipe-down`) implemented as a uv `step` in the fragment shader, each a
separate registered name (mirrors gl-transitions naming). Once dissolve (0029),
fade (0030) and the four wipes all match their pre-change output, **delete** the old
per-kind path — the `transition_blit_wiped` helper, the `glScissor` reveal, and the
`switch (tr.transition)` in `execute_plan`. This is the hard-cut completion: after
this slice there is exactly one transition substrate, no forked path (ADR-0030,
scenarios.md).

End-to-end: register the four wipe definitions, the demo picker shows them, a two-clip
timeline using each previews and exports, then the dead old path is removed.

## Acceptance criteria

- [ ] `wipe-right` / `wipe-left` / `wipe-up` / `wipe-down` are registered Transition
      Definitions; each previews and exports **visually indistinguishable** from the
      pre-change scissor wipes (on-device parity — HITL).
- [ ] The old transition executor path (`transition_blit_wiped`, the scissor reveal,
      and the per-kind `switch`) is deleted; only the two-sampler draw remains.
- [ ] No transition kind regresses (re-check dissolve + fade after the deletion).
- [ ] `test_scenario_matrix` stays green.

## Blocked by

- 0029 (substrate)
- 0030 (fade must also be ported before the old path can be deleted — deletion
  requires all six prior behaviours on the new substrate)
