# Audio pull Mixer (multi-clip / multi-track) + pull-fed preview sink

> Source: ADR-0007.

## What to build

Replace the single push audio branch with a **pull `Mixer`** that mixes N active
audio clips (across clips and tracks) in a canonical domain (48 kHz, stereo,
float32): each active clip's decoded PCM is resampled (libswresample) into the
domain, summed with a per-clip gain and limited; gaps / not-ready sources are
silence. Per-clip audio uses the same bounded ≤2 activation budget as video.

Rewire `AndroidAudioSink` from push-fed to **pull-fed**: a dedicated audio mix
worker pulls `Mixer.pull(block)` (decode/resample/mix on the worker) and fills
the `asink` ring, paced by ring free space. The Oboe callback stays drain-only
and keeps deriving the master clock from the device frame position.

## Acceptance criteria

- [ ] Two+ audio clips on the timeline mix to one output (overlapping and
      sequential), each resampled to the canonical domain.
- [ ] A/V stays in sync; the master clock advances across gaps (silence).
- [ ] No glitches/under-runs: no decode/resample happens on the Oboe callback.
- [ ] Per-clip gain attenuates that clip in the mix.
- [ ] The legacy push audio branch is removed (no dead path).

## Blocked by

- 0012 (clip/track model + activation budget)
