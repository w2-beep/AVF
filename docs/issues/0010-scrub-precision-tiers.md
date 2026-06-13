# Interactive scrub: keyframe-only while dragging, exact on settle

> **Superseded.** ADR-0006 was replaced by ADR-0013 (proxy-backed interactive
> scrub). The work is now tracked by:
> - [Issue 0025 — Background-fill the per-track Scrub Cache](0025-scrub-cache-background-fill.md)
> - [Issue 0026 — Proxy-backed interactive scrub on the render path](0026-proxy-backed-interactive-scrub.md)
>
> Backlog (post-unified-engine). Source: ADR-0006 (superseded).

## What to build

Add a precision tier to interactive seeking so dragging the progress bar tracks
the finger in real time. While the drag is in progress, seek presents the
nearest keyframe `K ≤ T` **without** decoding forward to `T` (cheap, GOP-granular
"jumping" picture); when the drag ends, a final exact seek decodes `K..T` and
snaps to the precise frame. The VideoTrackSource gains a keyframe-only fast path; the
Editor seek request carries an accuracy hint (`Keyframe` / `Exact`).

## Acceptance criteria

- [ ] Dragging across several GOPs updates the picture in real time (keyframe-granular), with no per-settle partial-GOP decode stall.
- [ ] Finger-up lands on the exact frame at `T` (decodes `K..T`).
- [ ] A keyframe-only seek does not corrupt the cache window: a following exact seek to the same region is a cache hit where expected.
- [ ] Frame-step (0007) and seek-while-playing (0006) are unaffected.

## Blocked by

- 0008 (collapsed unified Editor API — the accuracy hint attaches to the unified `seek`)
