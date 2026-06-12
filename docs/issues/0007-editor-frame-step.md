# Editor: frame stepping while paused

> Ready for AFK. Source: ADR-0004.

## What to build

While paused, step single frames forward/backward, landing on exact adjacent
frames regardless of frame rate, using the VideoTrackSource neighbor primitives.
`step(±n)` advances n frames in the given direction.

## Acceptance criteria

- [ ] While paused, `step(+1)` / `step(-1)` display the exact next / previous frame.
- [ ] Stepping is reversible and frame-rate independent (correct on VFR clips).
- [ ] `step(±n)` advances exactly n frames.
- [ ] **Req 5** (pause then frame step) works end-to-end.

## Blocked by

- 0002 (neighbor frame primitives)
- 0005 (clock-paced play/pause — establishes the cursor/paused state)
