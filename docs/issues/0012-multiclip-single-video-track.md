# Multi-clip on a single video track (VideoTrack + clip activation) + Clip data model

> Source: ADR-0008. First multi-clip slice.

## What to build

A `VideoTrack` that sequences multiple non-overlapping clips on one video track and
serves `VideoTrack.get_frame_at(timeline_T)` by selecting the active clip, mapping
timeline→source time, and pulling that clip's `VideoTrackSource`. Clip boundaries are
crossed seamlessly by **prefetching the next clip's `VideoTrackSource`** (prerolled to
its `source_in`) before the boundary; at most ~2 `VideoTrackSource`s are open per
track. Gaps render as black.

Also land the **Clip data model** change: `ClipDescriptor` gains `source_in`,
`source_out`, `timeline_start` (replacing the overloaded `t_start` / `t_end`),
propagated through JNI / Kotlin / demo.

## Acceptance criteria

- [ ] Two+ clips on one track play back in timeline order; the picture crosses
      clip boundaries with no stall (prefetch verified: ≤2 decoders open).
- [ ] Seek / step land on the exact frame of whichever clip covers T.
- [ ] A gap between clips renders black (and is steppable/seekable across).
- [ ] `timeline_start` places clips correctly; overlapping clips on one track are
      rejected.
- [ ] Audio plays for the active clip (single-clip-audio stub until 0014).

## Blocked by

- 0011 (Compositor root)
