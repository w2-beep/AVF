# 0033 — Import a starter batch of gl-transitions catalogue shaders (optional)

Type: AFK (no parity baseline — new transitions, judged "looks correct", lower bar)

## What to build

Demonstrate that "adding a transition is pure data" by vendoring a small starter batch
of published gl-transitions shaders (e.g. `circle-open`, `glitch-memories`,
`morph`) as Transition Definitions — no C++ change, just GLSL snippets + their param
schemas registered in the catalogue. Carry each shader's upstream licence header when
vendoring.

This is the payoff of ADR-0030: it should be possible to grow the transition library
without touching the executor, core, API, or JNI.

## Acceptance criteria

- [ ] At least three gl-transitions catalogue shaders are registered as Transition
      Definitions, each selectable from the demo picker and runnable on a two-clip
      timeline.
- [ ] Adding them touched no C++ / core / JNI — pure data + GLSL only (proves the
      substrate goal).
- [ ] Each vendored shader retains its upstream licence header.
- [ ] `test_scenario_matrix` stays green.

## Blocked by

- 0029 (substrate)
