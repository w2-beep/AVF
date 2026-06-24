# 0041 — Emoji colour-glyph path

Type: AFK

## Parent

ADR-0036 (a separate colour-bitmap path for emoji; deferred after MSDF 花字, seam reserved).

## What to build

Land the colour-glyph path the Glyph Atlas and Text Pass reserved a seam for, so
emoji and other colour glyphs (CBDT/COLR) render in text.

- **Atlas.** A colour-bitmap kind in the Glyph Atlas alongside the MSDF kind,
  filled on demand from a bundled emoji font (NotoColorEmoji).
- **Itemization.** The fallback cascade (0035) routes emoji codepoints to the
  emoji font / colour path.
- **Text Pass.** Colour glyphs draw as plain colour quads — they take
  positioning, the block transform and opacity, but NOT the SDF style effects
  (outline/glow/shadow do not apply to colour emoji).

## Acceptance criteria

- [ ] A Text Clip mixing text + emoji renders the emoji in colour and the text
      via MSDF, correctly interleaved by the itemization.
- [ ] Colour glyphs ignore outline/shadow (SDF-only effects) but honour
      position / transform / opacity.
- [ ] Adding the colour path did not change the MSDF path's behaviour for
      non-emoji text.
- [ ] Preview = Export for a text + emoji Text Clip.
- [ ] Unit tests + scenario tests stay green.

## Blocked by

- 0034 (text spine), 0035 (fallback itemization routes emoji to the colour path).
