# 0030 — Port fade-through-black to a Transition Definition

Status: FOLDED INTO 0029 — retiring the `TransitionKind` enum deletes the old
executor path in one slice, so the `fade` definition shipped together with the
substrate in 0029. Kept for history; nothing to build here.

Type: HITL (on-device parity is eye-verified)

## What to build

Add a `fade` (through black) Transition Definition on the new substrate and verify it
matches today's `kFadeThroughBlack` behaviour. Proves a non-trivial blend rule (both
sides vanish at the midpoint) flows through the gl-transitions wrapper + the existing
param machinery, not just the trivial `mix`.

End-to-end: register the `fade` definition (GLSL snippet only — no executor change),
the demo picker shows it, and a two-clip timeline using it previews and exports.

## Acceptance criteria

- [ ] `fade` is a registered Transition Definition; adding it required no executor
      C++ change (pure data + GLSL), proving the substrate from 0029.
- [ ] A `fade` transition previews and exports **visually indistinguishable** from the
      pre-change fade-through-black (on-device parity — HITL): outgoing → black over
      `[0, 0.5]`, incoming from black over `[0.5, 1]`.
- [ ] `test_scenario_matrix` stays green.

## Blocked by

- 0029 (substrate + catalogue must exist)
