# M1-04 — Export frame-identical to preview under speed

## What to build

Confirm and lock that Export honours per-clip Speed identically to Preview. Both
already pull the same `Mixer` → `AudioTrack` (audio) and `Compositor` →
`VideoTrack` (video), so Speed should flow through with no separate integration;
this slice is the wiring check plus the parity guarantee and its test.

## Acceptance criteria

- [ ] Exporting a clip at 0.5× and 2× produces a file whose duration matches the
      derived timeline duration.
- [ ] Exported frames match Preview frame-for-frame at the same timeline-times
      under speed.
- [ ] Exported audio matches the previewed (stretched) audio, including the
      Pitch Follow setting.

## Blocked by

- M1-02
