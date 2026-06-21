# 0029 — Transition shader substrate + name-keyed catalogue (full built-in set)

Type: HITL (on-device parity is eye-verified — the executor has no host coverage)

> Scope note (revised during build): retiring the `TransitionKind` enum forces the
> old per-kind `switch`/`glScissor` executor path to be **deleted in this slice** —
> it cannot survive the enum's removal. To keep the demo from losing transitions
> mid-migration, 0029 ships the **full built-in set on the new substrate at once**
> (`dissolve`, `fade`, `wipe-right/left/up/down`). Issues **0030 (fade) and 0031
> (wipes + delete old path) are folded into this slice** and closed as such; the
> remaining roadmap is 0032 (slide/push) + 0033 (catalogue import).

## What to build

Stand up the two-sampler Transition substrate end-to-end, retire the closed
`TransitionKind` enum, delete the old per-kind `switch`/`glScissor` path, and ship
the full built-in set of Transition Definitions on the new substrate — each verified
to match its pre-change look. This is the foundational vertical slice: it must cut
through every layer at once because the new identity model (name-keyed) and the old
one (ordinal enum) cannot coexist (ADR-0030).

End-to-end behaviour:

- A Transition Instance names a Transition Definition (a `{name, shader, param
  schema}` template, reusing the Effect Definition machinery) instead of a
  `TransitionKind` ordinal. `Editor::add_transition` takes a transition name + a
  Transition Instance (mirroring how Clip Effects take an Effect Instance).
- `core/render_plan_synth` carries the transition's name + params (opaque to core)
  in place of the kind enum; the scalar progress `p` and window math are unchanged.
  Name→definition resolution is host-testable.
- The Android executor renders the outgoing picture to a full-canvas texture
  (`from`, effects + aspect-fit baked in), the incoming picture to a second
  full-canvas texture (`to`), then issues ONE draw through a transition program that
  samples `u_from` / `u_to` with `u_progress`. The two `from`/`to` intermediates are
  owned by `CompositorFbo`, allocated lazily, and torn down with the FBO.
- The six built-in definitions are two-sampler fragment shaders over `u_from` /
  `u_to` / `u_progress`: `dissolve` = `mix(from, to, p)`; `fade` = weighted sum that
  vanishes both sides at p=0.5 (through transparent black); the four `wipe-*` use a
  `step` edge that marches with p. (Verbatim gl-transitions snippet wrapping is a
  0033 concern; these hand-ports are written directly on the substrate.)
- The demo transition picker lists registered transition names (not enum ordinals)
  and passes the chosen name as a string over JNI.

## Acceptance criteria

- [ ] `Editor::add_transition` authors a Transition Instance by name; the
      `TransitionKind` enum, its JNI ordinal contract, and the old `switch`/
      `glScissor` executor path are all removed.
- [ ] A single-track two-clip timeline previews and exports for **each** built-in
      (`dissolve`, `fade`, `wipe-right/left/up/down`), each **visually
      indistinguishable** from its pre-change look (on-device parity — HITL). NOTE:
      wipe up/down orientation depends on the canvas v_uv convention; if a device
      check shows them flipped, swap the two `step` edges (one line, no executor change).
- [ ] The realtime composite path still never decodes (no-stall prewarm of frozen
      boundary frames unchanged); play / seek / step / export all read the same
      prewarmed snapshots.
- [ ] `from` / `to` intermediate textures are owned and torn down by `CompositorFbo`
      (no leak across an FBO rebuild / Project Resolution change).
- [ ] Host tests cover name→definition resolution; `test_scenario_matrix` stays green
      (anti-ripple property holds regardless of substrate).
- [ ] Demo picker is populated from the registered transition catalogue.

## Blocked by

- None - can start immediately. (Decision: ADR-0030.)
