# Editor: clock-paced play/pause off the audio master clock

> Ready for AFK. Source: ADR-0004.

## What to build

Play and pause single-track preview by advancing the **timeline cursor** at
frame rate, paced off the **audio master clock**, presenting VideoTrackSource frames
through the 2D effect path. `play` starts audio and the paced advance from the
current cursor; `pause` stops the advance and holds the current frame without
flushing — the decoder parks under back-pressure so resume is instant.

## Acceptance criteria

- [ ] `play()` from cursor 0 renders video and audio in sync to EOS (A/V offset within tolerance, corrected by the existing PLL).
- [ ] `pause()` freezes on the current frame; resume continues from the same point with no re-decode (instant).
- [ ] Forward playback sustains frame rate (relies on 0001).
- [ ] **Req 1** (import → preview plays) works end-to-end.

## Blocked by

- 0004 (prepare + timeline worker + audio branch)
