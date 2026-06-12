# VideoTrackSource: exact neighbor frame primitives

> Ready for AFK. Source: ADR-0004.

## What to build

Expose exact **adjacent-frame** access relative to the currently returned
frame: step to the next frame and to the previous frame, independent of frame
rate (must be correct on variable-frame-rate content). Forward step decodes one
more frame in order; backward step is a cache hit within the current GOP, or
seeks the prior GOP when crossing a boundary.

This is the primitive Req 5 (frame stepping) builds on; it replaces the
demo's fixed `±33 ms` approximation.

## Acceptance criteria

- [ ] `step_forward` then `step_backward` returns to the exact same PTS (reversible) across a sequence of N steps.
- [ ] Backward step within a GOP returns without a decode/seek (cache hit; measurably fast).
- [ ] Backward step across a GOP boundary returns the correct preceding frame.
- [ ] Correct on a variable-frame-rate clip: steps land on real frame boundaries, not fixed time offsets.

## Blocked by

- None — can start immediately (parallel with 0001).
