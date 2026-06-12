# Effect Track scope=track:<id> (per-track targeting)

> Source: ADR-0010.

## What to build

Add the second Scope value to Effect Track: `track:<id>`, which runs the effect on
**one specific track's** frame *before* it is composited, rather than on the final
composite. This is the per-track effect concept (the old "13f" idea) realised
through the Effect Track scope axis: an effect span targets a single declared
track id, and the Compositor applies the effect pass to that track's picture in
its own render step.

Builds directly on 0017's data model (the `scope` field already exists); this slice
adds the `track:<id>` value and the pre-composite per-track pass.

## Acceptance criteria

- [ ] An effect span with `scope = track:<id>` affects only that track's picture,
      leaving other tracks untouched in the composite.
- [ ] `global` (0017) and `track:<id>` spans can coexist on the timeline.
- [ ] Verifiable on device: a per-track effect (e.g. grayscale one track in a PIP)
      while the other track stays in colour.

## Blocked by

- 0017 (Effect Track global span)
