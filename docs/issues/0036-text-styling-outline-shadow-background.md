# 0036 — Text styling: outline / shadow / background / alignment / spacing

Type: AFK

## Parent

ADR-0036 (engine-side text — MSDF makes 描边/发光/阴影 cheap GPU threshold bands).

## What to build

Grow `TextSpec` and the Text Pass from "fill-only" to the 剪映-basic styling set,
exploiting the MSDF Glyph Atlas.

- **TextSpec** gains: `outline` (描边: width + colour), `shadow` (阴影:
  dx/dy/blur + colour), `background` (colour + corner radius + padding),
  `align` (horizontal), `letter_spacing` (字间距), `line_spacing` (行距),
  `wrap_width` (optional, normalised; empty = no wrap).
- **Core layout** honours alignment, letter/line spacing and wrapping at
  `wrap_width` when producing per-glyph positions (host-tested).
- **MSDF shader** in the Text Pass renders outline and glow/shadow as distance
  threshold bands from the same atlas (no re-raster); background is a rounded
  rect drawn behind the glyphs.

## Acceptance criteria

- [ ] Core unit tests assert wrapped/aligned per-glyph positions and the
      measured block size for given spacing + `wrap_width`.
- [ ] A demo multi-line Text Clip shows fill + outline + shadow + a rounded
      background, with selectable alignment and spacing.
- [ ] Outline/shadow come from the MSDF atlas (no second rasterization of the
      glyphs at a different size).
- [ ] Preview = Export at Project Resolution for a styled Text Clip.
- [ ] Unit tests + scenario tests stay green.

## Blocked by

- 0034 (text spine: TextSpec, MSDF atlas, Text Pass).
