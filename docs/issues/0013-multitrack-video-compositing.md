# Multi-track video compositing (z-order over + per-clip opacity)

> Source: ADR-0008.

## What to build

Extend the `Compositor` to fan out to N video tracks at timeline-time T and
composite them top-down: **z-order = track order** (later track on top), **"over"
blending with a per-clip opacity** (default 1.0). A track with a gap at T
contributes nothing (transparent); lower tracks show through. Each track's frame
runs its 2D-rooted effect chain first, then composites into an FBO that the sink
presents. Per-pixel source alpha and Transitions are out of scope.

## Acceptance criteria

- [ ] Two video tracks composite: the top track (with opacity < 1.0) blends over
      the lower track (picture-in-picture / overlay).
- [ ] Track order determines z (reordering tracks changes which is on top).
- [ ] A gap on the top track at T shows the lower track through.
- [ ] Multi-pass effects per track render correctly before compositing.
- [ ] Preview stays in A/V sync (audio master clock, video paced).

## Blocked by

- 0012 (VideoTrack + clip activation)
