# Editor: prepare() split + timeline worker + standalone audio branch

> Ready for AFK. First user-visible vertical slice (Req 2). Source: ADR-0004.

## What to build

Let the Editor **prepare** a clip for random access without starting playback,
and serve frame-accurate seeks while paused. Introduce a single
**timeline-worker** that owns the VideoTrackSource and the shared GL context, and
split `prepare()` out of `play` so that after import the user can seek to any
time and see the exact frame (with effects) before ever pressing play.

Restructure the preview graph so **audio is a standalone push branch** that
provides the master clock, and video no longer flows through the push video
branch (it comes from the VideoTrackSource via the timeline worker). The legacy push
video path stays in place until 0008.

## Acceptance criteria

- [ ] After `prepare()` with no `play`, `seek(T)` presents the exact frame covering T, with effects applied, while paused.
- [ ] Seeking to several times in sequence each lands frame-accurately.
- [ ] The audio branch reaches a ready state and exposes a master clock without playing.
- [ ] No regression: the existing play path still functions (old path retained until 0008).
- [ ] **Req 2** (import → seek without preview) works end-to-end.

## Blocked by

- 0001 (streaming forward decode)
- 0003 (2D-rooted effect chain)
