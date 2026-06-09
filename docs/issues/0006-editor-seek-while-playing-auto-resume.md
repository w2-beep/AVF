# Editor: seek-while-playing auto-resume (audio-master-gate)

> Ready for AFK. Source: ADR-0004.

## What to build

Seeking during playback lands on the exact target frame and **automatically
resumes** playback from there, with audio converging. The audio branch seeks and
re-anchors the master clock; the video cursor jumps and freezes on the exact
target frame; the paced advance resumes only once the audio clock passes its
re-anchor grace window. A brief mute + freeze at the jump is acceptable, and the
existing PLL absorbs the sub-frame offset. Seeking while paused lands and holds.

## Acceptance criteria

- [ ] `seek(T)` during playback shows the exact frame at T, then auto-resumes playing from T with A/V in sync.
- [ ] `seek(T)` while paused lands on the exact frame at T and stays paused.
- [ ] Rapid repeated seeks coalesce with no deadlock and no drift.
- [ ] **Req 3** (seek during preview) and **Req 4** (pause then seek) work end-to-end.

## Blocked by

- 0005 (clock-paced play/pause)
