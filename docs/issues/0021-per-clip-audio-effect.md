# Per-clip audio effect (audio Clip Effect)

> Source: ADR-0010.

## What to build

Add the **audio analogue of Clip Effect**: a DSP effect attached to a single audio
clip, moving and trimming with it, applied to that clip's PCM before it is summed
in the Mixer. This mirrors 剪映's model, where audio effects (变声 / 混响 / EQ /
淡入淡出) are all clip-attached — there is no audio "Effect Track over the mix"
(audio has no z-order). A master / whole-mix audio effect is explicitly out of
scope.

Tracer bullet: one DSP effect (e.g. per-clip fade-in/out or simple gain envelope)
applied in the audio pull path before mixing, wired through the API.

## Acceptance criteria

- [ ] An audio effect can be attached to a single audio clip via the API.
- [ ] The effect alters only that clip's contribution to the mix (other clips
      untouched), correctly across the clip's trimmed range.
- [ ] A/V stays in sync; no glitches/under-runs (effect runs on the mix worker,
      not the Oboe callback).

## Blocked by

- None - can start immediately (builds on 0014 pull Mixer).
