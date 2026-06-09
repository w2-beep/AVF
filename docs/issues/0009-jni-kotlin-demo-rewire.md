# JNI + Kotlin + demo rewire to unified API

> Ready for AFK. End-to-end on-device slice. Source: ADR-0004.

## What to build

Rewire the JNI bridge, the Kotlin `NativeEditor` wrapper, and the demo Editor
screen to the unified API: import **prepares** the clip, the seek bar issues
`seek`, the frame buttons issue `step`, and the scrub toggle is removed.

## Acceptance criteria

- [ ] On-device: import → tap preview plays (**Req 1**).
- [ ] Without previewing, dragging the bar seeks to the exact frame (**Req 2**).
- [ ] Seek during playback resumes from the new position (**Req 3**).
- [ ] Pause then seek lands on the exact frame (**Req 4**).
- [ ] Pause then frame-step ±1 lands on adjacent frames (**Req 5**).
- [ ] No references to the retired native methods remain.

## Blocked by

- 0008 (unified API + retired old paths)
