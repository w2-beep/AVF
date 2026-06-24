# 0038 — Per-glyph stagger animation (Text Pass internal)

Type: AFK

## Parent

ADR-0036 (per-glyph animation v1 = Property Curves + a Text-Pass-internal stagger).

## What to build

The first taste of 花字: per-glyph animation realised inside the Text Pass as a
phase-shifted application of the clip's Property Curves, ordered by glyph index
(each glyph starts its motion slightly after the previous one).

No animation DSL: reuse the same Property Curve / Keyframe machinery that drives
whole-block transform/opacity (0037). The Text Pass applies, per glyph, the
resolved curve value at a glyph-staggered phase offset, so a single
fade/scale/translate curve becomes a "字一个个蹦出来" entrance.

## Acceptance criteria

- [ ] A demo Text Clip with an entrance curve animates glyph-by-glyph (staggered
      by glyph order), not the block as a whole.
- [ ] The stagger amount is a parameter; zero stagger reproduces whole-block
      animation (0037), proving it is the same machinery.
- [ ] Per-glyph quads stay internal to the Text Pass — no glyph Render Nodes in
      the FramePlan.
- [ ] Preview = Export for a per-glyph-animated Text Clip.
- [ ] Unit tests + scenario tests stay green.

## Blocked by

- 0034 (text spine), 0037 (Property Curve parity on Text Clip).
