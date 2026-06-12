# Generative / overlay Effect Track effects

> Source: ADR-0010.

## What to build

Extend Effect Track beyond adjustment-only to **generative / overlay** effects
that *add* new content independent of what is below (剪映's 流星雨 / 光斑 / particle
overlays), rather than re-processing the composite. These are closer to a
procedural source clip composited on top, so this needs its own design pass for
how a source-less effect contributes pixels (and alpha) into the composite.

This is a HITL design slice — confirm the rendering model (overlay-as-source vs
additive pass) before implementing.

## Acceptance criteria

- [ ] Design recorded for how generative effects feed the composite (alpha /
      blend mode).
- [ ] At least one generative overlay effect renders over the composite during its
      time span.
- [ ] Adjustment-type Effect Track behaviour (0017) is unaffected.

## Blocked by

- 0017 (Effect Track global span)
