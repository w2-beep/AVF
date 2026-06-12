# Compositor as the pull-tree root (single track / single clip)

> Source: ADR-0003, ADR-0008. Pure refactor — no user-visible change.

## What to build

Introduce the `Compositor` as the root of the by-time video pull tree, even with
just one track and one clip. The timeline worker stops calling the clip's
`VideoTrackSource` directly and instead calls `Compositor.get_frame_at(T)` /
`advance_next`, which for a single track is a pass-through over that one
`VideoTrackSource`. This establishes the root abstraction (ADR-0003) and de-risks
multi-clip / multi-track without changing behaviour.

## Acceptance criteria

- [ ] Preview (play / pause / seek / step) behaves identically to today, now
      routed through `Compositor` over one `VideoTrackSource`.
- [ ] The Compositor presents through the existing 2D-rooted effect chain.
- [ ] No regression of Req 1–5 (single-clip preview).

## Blocked by

- None (current single-track preview is green).
