# 0034 — Text Clip spine: static MSDF text on screen, preview = export

Type: HITL (stands up the FreeType/HarfBuzz/msdfgen dependency, a new core text module, and a new GL Text Pass — a string of architectural firsts worth a human checkpoint)

## Parent

ADR-0036 (engine-side text via FreeType + HarfBuzz + MSDF).

## What to build

The thinnest end-to-end Text Clip: a single static line of text renders on the
timeline and is frame-identical in Preview and Export.

This cuts through every layer once:

- **API/JNI.** `ClipDescriptor` gains an optional `TextSpec` (a non-empty
  `text` marks the clip a Text Clip: no `source_uri`, silent, picture from a
  Text Pass). v1 `TextSpec` carries only `content`, `font_id`, `size`
  (Project-Resolution-relative), and `fill` colour. `TextSpec` crosses JNI as a
  Kotlin data class with cached FieldIDs (ADR-0012 precedent).
- **Stored duration generalised.** Replace the Freeze-only stored-duration path
  with one still-clip stored-duration field shared by Freeze and Text Clip
  (CONTEXT *Clip* lists both as the exception). A Text Clip occupies its stored
  timeline duration, silent.
- **Core (host-testable).** Shaping (HarfBuzz) + single-font layout → per-glyph
  `(glyph_id, x, y, advance)`; **single bundled font, NO fallback yet**. MSDF
  generation (msdfgen) → a Glyph Atlas keyed by (font, glyph id). All pure core,
  beside `clip_time_map` / `render_plan_synth`.
- **Platform Text Pass (execute-time).** `ClipRenderItem.source` becomes
  `CachedFrame | TextSource` (amends ADR-0016). The executor runs the Text Pass:
  upload the Glyph Atlas, draw per-glyph quads with an MSDF fragment shader into
  ONE output texture, which then flows through the ordinary Layout/opacity/
  composite path. Static text renders once and holds (Freeze-like).
- **Build.** FreeType + HarfBuzz + msdfgen vendored and linked in BOTH
  `build-host` (for core unit tests) and `build-android`.

## Acceptance criteria

- [ ] A `ClipDescriptor` with a `TextSpec` (content/font_id/size/fill) and a
      stored duration places a Text Clip that shows the text for that duration,
      silent, on a video track.
- [ ] Core unit tests assert the shaped per-glyph positions for a known string +
      bundled font (host, no device).
- [ ] The text renders in Preview and is pixel-identical in Export at Project
      Resolution.
- [ ] MSDF atlas generation for the clip's glyphs runs off the render thread
      (kicked off at prepare / TextSpec commit), not synchronously inside the
      Text Pass on the hot path (ADR-0036 §8).
- [ ] The Text Clip composes through the existing Layout/opacity path (e.g. a
      half-canvas `dst_rect` at opacity 0.5 places and fades the text) with no
      new code path in `get_frame_at`.
- [ ] `cmake --build build-host --target avf_unit_tests` and
      `cmake --build build-android` both succeed with the new dependencies.
- [ ] Existing scenario tests stay green.

## Blocked by

- None — can start immediately.
