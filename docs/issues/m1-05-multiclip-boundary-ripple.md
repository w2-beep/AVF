# M1-05 — Multi-clip: boundary tail flush + app-side ripple

## What to build

Make Speed correct across multiple sequential clips of different Speeds on one
track. Each clip is one continuous `AudioStretch` session: at the clip boundary
the algorithm latency tail is `flush()`ed so a clip's audio is whole; the
continuous session's total output frames equal the clip's derived timeline
duration (round(input/speed)), trimmed/padded to the exact frame budget. Ripple
of following clips when a Speed change alters a clip's length is handled by the
caller (the demo recomputes `timeline_start`s and re-`prepare`s); the core keeps
explicit positions + non-overlap validation.

## Acceptance criteria

- [ ] A timeline of two+ clips at different Speeds plays with correct per-clip
      timing and total timeline length.
- [ ] Clip boundaries have no audible click/gap (tail flushed; verify by ear —
      HITL).
- [ ] Changing one clip's Speed ripples following clips (app-side) without
      overlap-rejection from `prepare`.
- [ ] Export of a multi-clip mixed-speed timeline matches preview.

## Blocked by

- M1-02
