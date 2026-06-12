# Keyframes / time-varying effect parameters

> Source: ADR-0010.

## What to build

Make effect parameters vary over timeline-time via **keyframes**: a param value is
defined at keyframe times and interpolated between them, evaluated per output
frame. This is the foundation for fades and animated effects (e.g. opacity or
effect-intensity ramping from 0→1 across a span). Applies to the shared `GLEffect`
parameter layer, so both Clip Effect and Effect Track benefit.

## Acceptance criteria

- [ ] A param can carry ≥2 keyframes and is interpolated per frame between them.
- [ ] A fade (e.g. effect intensity 0→1 over a span) renders smoothly during
      preview and lands correctly under seek/step.
- [ ] Static params (no keyframes, 0019) keep working as a degenerate case.

## Blocked by

- 0019 (effect parameter system)
