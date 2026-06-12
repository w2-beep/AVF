# Effect definition parameter system

> Source: ADR-0010.

## What to build

Promote effects from bare param-less shaders to a parameterised **effect
definition** — `GLEffect{name, shader, params}` — shared by both **Clip Effect**
and **Effect Track**. Params are static values for now (e.g. blur radius,
intensity, colour). This replaces the tracer-bullet grayscale/invert/passthrough
shaders used by 0017 with a real definition that carries tunable uniforms, wired
through the API into the GL pass.

## Acceptance criteria

- [ ] A single `GLEffect` definition shape is consumed by both Clip Effect and
      Effect Track pipelines (one place to add a new effect).
- [ ] At least one parameterised effect (e.g. adjustable-intensity grayscale or a
      blur with radius) is settable via the API and visibly responds to the param.
- [ ] Existing param-less effects keep working (param defaults).

## Blocked by

- 0017 (Effect Track global span)
