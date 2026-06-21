# 0029 — Transition shader substrate + name-keyed catalogue (dissolve tracer bullet)

Type: HITL (on-device parity is eye-verified — the executor has no host coverage)

## What to build

Stand up the two-sampler Transition substrate end-to-end and retire the closed
`TransitionKind` enum, shipping exactly one Transition Definition (`dissolve`) that
is verified to match today's dissolve. This is the foundational vertical slice: it
must cut through every layer at once because the new identity model (name-keyed) and
the old one (ordinal enum) cannot coexist (ADR-0030).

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
- The `dissolve` definition follows the gl-transitions contract
  (`vec4 transition(vec2 uv)` + `getFromColor`/`getToColor` + `progress`); a fixed
  wrapper supplies the helpers. `dissolve` = `mix(from, to, progress)`.
- The demo transition picker lists registered transition names (not enum ordinals)
  and passes the chosen name as a string over JNI.

## Acceptance criteria

- [ ] `Editor::add_transition` authors a Transition Instance by name; the
      `TransitionKind` enum and its JNI ordinal contract are removed.
- [ ] A single-track two-clip timeline with a `dissolve` transition previews and
      exports, and is **visually indistinguishable** from the pre-change dissolve
      (on-device parity check — HITL).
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
