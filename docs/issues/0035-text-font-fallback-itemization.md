# 0035 — Font fallback itemization (core)

Type: AFK

## Parent

ADR-0036 (engine-side text — fonts are bundled + registrable, fallback is a core cascade).

## What to build

Make mixed-script text render correctly by segmenting a string into runs by font
coverage and shaping each run with the font that covers it.

Pure-core itemization: given the text + the resolved font set, walk the
characters, and for each run pick the first font in the cascade
(primary → bundled CJK → tofu; emoji slot reserved for 0041) that has a glyph for
it. Each run is then shaped (HarfBuzz) against its own font. This is the
error-prone logic the repo wants host-tested, so it lives in core beside the
shaping/layout module from 0034.

## Acceptance criteria

- [ ] Core unit tests assert run segmentation + chosen font for mixed
      Latin + 中文 strings, and for a string with an uncovered codepoint
      (falls through to tofu), all host-side.
- [ ] A demo Text Clip with a mixed Latin + 中文 string renders every glyph
      correctly (no tofu where the bundled CJK font covers it).
- [ ] Fallback order is a single declared cascade in core, not duplicated per
      call site.
- [ ] Unit tests + scenario tests stay green.

## Blocked by

- 0034 (text spine: shaping/layout/atlas + the bundled font set).
