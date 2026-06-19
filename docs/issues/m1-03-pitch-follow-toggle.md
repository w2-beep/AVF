# M1-03 — Pitch Follow (声音变调) toggle

## What to build

Add the per-clip Pitch Follow flag (剪映's "声音变调"), default **off**
(pitch preserved). When on, pitch tracks Speed — realised through the same
`AudioStretch` path as a transpose of `12·log2(Speed)` semitones, so the output
frame count (and therefore A/V timing) is identical to the pitch-preserved case.

`ClipDescriptor`/`TrackClip` gain a `pitch_follow` bool; the demo exposes a
toggle.

## Acceptance criteria

- [ ] Pitch Follow off (default): pitch unchanged under speed (unchanged from
      M1-02).
- [ ] Pitch Follow on: faster = higher pitch ("chipmunk"), slower = lower, via a
      `12·log2(Speed)` transpose.
- [ ] Toggling does not change clip timeline duration or A/V sync.

## Blocked by

- M1-02
