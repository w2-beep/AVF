# Effect Track: global adjustment effect over a time span

> Source: ADR-0010.

## What to build

Introduce **Effect Track** as a first-class track kind that carries time-ranged
effects instead of a source. An effect span declares an explicit **Scope**; this
slice implements **`scope = global` only** (the whole composited frame) and
**adjustment-only** effects (take the composite as input, re-render it — e.g.
grayscale), reusing the existing param-less shaders as a tracer bullet.

End-to-end path: an `add_effect_span(effect_track_id, effect, t0, t1)` API on the
Editor; the Compositor, after compositing all media tracks into its FBO
accumulator, runs the effect pass on that final composite for timeline-times
inside `[t0, t1)` and passes through unchanged outside the range; plus JNI / Kotlin
/ demo UI to declare an effect track and add one span.

The `scope` field is carried in the data model from day one so `track:<id>` can be
added later as a new value on an existing axis, not a rewrite.

## Acceptance criteria

- [ ] An effect track can be declared and given a time-ranged adjustment effect
      (e.g. grayscale) via the public API.
- [ ] During `[t0, t1)` the whole composited preview shows the effect; outside the
      range it is a pass-through (as if the effect track were absent).
- [ ] Works over a multi-track composite (the effect covers all tracks at once).
- [ ] Seek / step land correctly inside and outside the effect span.
- [ ] Demo UI can add an effect span and the behaviour is verifiable on device.

## Blocked by

- 0016 (explicit track stack)
