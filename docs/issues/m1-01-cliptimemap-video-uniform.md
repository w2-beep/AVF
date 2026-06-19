# M1-01 — ClipTimeMap engine + video uniform speed, single clip, end-to-end

## What to build

Introduce per-clip Speed (uniform / constant Speed Curve) and prove it end-to-end
on the **video** path for a single clip. A clip authored at Speed `s` occupies a
derived timeline duration of `trimmed_source_span / s`, and the preview shows the
correct source frame for each timeline-time.

Core of the slice is the `ClipTimeMap` value type (ADR-0017): a pure,
unit-testable object built from `{Speed Curve, source_in, source_out}` that owns
the `source-time ↔ timeline-time` mapping for a clip. For M1 the curve is a single
constant Speed, but the engine is the general cumulative-table one (no linear
fast path) so M2 curve authoring drops in without rework. It exposes:
`timeline_duration()`, `source_at(timeline)`, `timeline_at(source)`,
`speed_at(timeline)`.

`ClipDescriptor`/`TrackClip` gain a `speed` field (clamped to `[0.1, 10]` at the
authoring layer only). `editor::prepare` computes timeline extents / overlap
validation via `ClipTimeMap::timeline_duration()`, and `VideoTrack` selects the
source frame via `ClipTimeMap::source_at(...)` instead of the current
`source_in + (T - timeline_start)`. The demo exposes a Speed input that
re-`prepare`s and seeks back to the playhead.

Audio is out of scope for this slice (use a silent / no-audio clip, or leave audio
known-desynced until M1-02).

## Acceptance criteria

- [ ] `ClipTimeMap` unit tests: constant Speed degenerates to the linear map
      (`source_at = source_in + tl·s`, `timeline_duration = span/s`), `source_at`
      and `timeline_at` round-trip, and endpoints/bounds are exact.
- [ ] A single video clip at 0.5× and 2× plays over the correct (derived) timeline
      length with the correct frame shown at each timeline-time.
- [ ] Preview and Export pick the same frame at a given timeline-time under speed
      (frame-identical rule preserved).
- [ ] Speed is clamped to `[0.1, 10]` exactly once, at the authoring layer.
- [ ] `editor::prepare` extent/overlap validation uses `ClipTimeMap`.

## Blocked by

None - can start immediately.
