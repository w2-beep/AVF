---
status: proposed
amends: ADR-0016 (ClipRenderItem source can be a Text Pass spec, not only a pre-pulled CachedFrame)
---

# Text Clip: engine-side FreeType + HarfBuzz + MSDF, rendered by a two-level Text Pass

## Context

剪映/CapCut 文字/字幕 is a first-class feature: styled text overlays with 描边 /
阴影 / 背景, free transform + keyframes, and — the high bar — per-glyph 花字
(逐字动画, per-glyph GPU effects). We want this on top of the existing pull-mode
Compositor (ADR-0008/0016): a `Clip` produces one source texture, which flows
through Layout transform (ADR-0034), opacity, Clip Effects (ADR-0012) and
top-down composite.

A `Freeze` (ADR-0032) already proved the engine can carry a **still clip** — one
fixed picture, a *stored* timeline duration, silent — that "composes with
effects, transitions, Layout and opacity for free". An imported image clip is
listed there as a future still clip with "its own picture source path". Text is
the same shape: a generated still picture whose pixels come from rasterizing
text+style instead of decoding media.

The hard part is *how* the text picture is produced. Two upstream forks decided
this ADR:

1. **Where text is rasterized.** Android ships a full text stack
   (`Paint`/`StaticLayout`) that gives shaping, bidi, line-break, CJK + emoji
   fallback and 描边/阴影 essentially for free, rendered to a `Bitmap` we could
   upload as a texture. That is the cheapest path and is *sufficient for basic
   subtitles*. But it cannot give resolution-independent vector scaling, and it
   does not cleanly expose per-glyph geometry for 花字 inside our own GL
   pipeline. CapCut's own font sizing is documented as a self-contained,
   cross-platform, resolution-independent unit — strong evidence it uses a
   self-built FreeType/HarfBuzz(-via-Skia) stack precisely to escape platform
   text engines.
2. **Ambition.** We chose B (剪映级花字: per-glyph animation, per-glyph GPU
   effects, resolution-independent big titles), not A (basic subtitle styling).
   B is what makes the platform path insufficient and justifies the cost of a
   self-built stack.

## Decision

Build an **engine-side text stack on FreeType + HarfBuzz + MSDF**, with the
shaping/layout/rasterization living in **host-testable `core`** and only GL
upload + draw at the Android platform layer. A Text Clip's picture is produced
by a **two-level Text Pass**.

1. **Text Clip is a still clip, signalled by an optional `TextSpec` on the
   existing `ClipDescriptor`.** Mirroring how the still-clip stored duration
   (`still_duration`, generalized from ADR-0032's `freeze_duration`) overloads a
   clip into a Freeze, a non-empty `ClipDescriptor::text` (a `TextSpec`) makes the
   clip a Text Clip: `source_uri` empty, silent, picture from a Text Pass. One
   clip model, one `add_clip` path; it composes with Layout/opacity/Clip
   Effects/transitions/z-order unchanged. Rejected: a separate
   `TextClipDescriptor` + add API (splits the clip model, forces branches in
   timeline ordering / track logic).

2. **Stored duration is generalised to a still-clip field** shared by Freeze and
   Text Clip, rather than each carrying its own duration. CONTEXT's *Clip* entry
   already lists both as the "stored duration" exception; the field follows the
   concept.

3. **The FreeType + HarfBuzz stack is a `core` third-party dependency.** Shaping
   (HarfBuzz → glyph runs), layout (line break / alignment / letter+line
   spacing → per-glyph `(glyph_id, x, y, advance)`), the font-fallback
   itemization cascade, text-block measurement, and MSDF generation are **pure
   core, host-testable** value logic (the `ClipTimeMap` / `render_plan_synth`
   pattern). This is a real trade-off: `core` was zero-third-party and
   `build-host` now links FreeType/HarfBuzz/msdfgen. Accepted because text layout
   is exactly the "hard, error-prone logic worth host-testing" that the repo's
   feature-workflow rule says to push into core. The platform layer is a thin
   adapter: upload the core-produced Glyph Atlas as a GL texture and draw
   per-glyph quads with the existing effect-shader substrate.

4. **Glyph Atlas: MSDF for outline glyphs + a separate colour-bitmap path for
   emoji.** MSDF (multi-channel SDF, msdfgen) makes outline glyphs
   resolution-independent (one entry per (font, glyph id) serves all sizes) and
   makes 描边/发光/阴影 cheap GPU threshold bands. Colour glyphs (emoji,
   CBDT/COLR) cannot be SDF, so they take a separate plain colour-quad path that
   gets positioning/opacity but NOT the SDF style effects. The atlas is filled
   on demand and LRU-evicted (CJK cannot be pre-baked). **Emoji is deferred** to
   after MSDF 花字, but the Text Pass interface reserves the colour-glyph seam so
   adding it later does not break the pass.

5. **Fonts are bundled + registrable; fallback is a core cascade.** v1 bundles a
   controlled font set (a Latin+CJK Noto Sans CJK SC; NotoColorEmoji rides with
   the emoji path later) for deterministic, device-invariant rendering — the
   whole point of a self-built stack. A font-registration API lets the host/user
   add fonts (剪映 parity). The fallback chain (primary → CJK → emoji(later) →
   tofu) is pure-core itemization, host-testable. Rejected: reading
   `/system/fonts` + parsing `fonts.xml` — reintroduces per-OEM device variance,
   defeating the consistency that motivated the self-built stack.

6. **Two-level Text Pass preserves the "one clip = one source texture"
   invariant.** The Text Pass renders all glyphs (with per-glyph styling and
   per-glyph animation) into ONE output texture; that texture is the Text Clip's
   `ClipRenderItem.source` and flows through the ordinary Layout/opacity/Clip
   Effect/composite path. Per-glyph quads are Text-Pass-internal, NOT Render
   Nodes in the FramePlan. Rejected: glyphs as first-class FramePlan render items
   (explodes the plan, breaks the source-texture invariant, forces
   layout/opacity/effect logic to understand glyphs).

7. **The Text Pass runs at EXECUTE time; `ClipRenderItem.source` becomes
   `CachedFrame | TextSource` (amends ADR-0016).** A Text Clip has no decode, so
   nothing is pulled at synthesise. The synthesiser attaches a `TextSource` (a
   handle to the cached shaped-layout + Glyph Atlas); the executor runs the Text
   Pass to produce the source texture, then proceeds normally. ADR-0016's
   "synthesise assembles data, only execute touches GL" principle holds — text
   rendering *is* execute-time GL.

8. **Shaped layout + Glyph Atlas are cached by `(content + style + font)`;
   changing `TextSpec` tears down and rebuilds** (the ADR-0012 "args live on the
   descriptor, mutate = teardown+rebuild" rule). Shaping + MSDF generation are
   CPU-heavy and never run per frame. **Static text renders its texture once and
   holds** (Freeze-like hold-last); only when per-glyph animation is active does
   the Text Pass re-render per frame. So seek/scrub/export reuse the existing
   timeline machinery and text is cheap at any T.

   **Atlas fill is kicked off at TextSpec commit, async, off the render thread.**
   Unlike a game's runtime text, a video editor's text is *authored*: the instant
   the host sets/edits a TextSpec we know the exact glyph set, well before the
   playhead reaches the clip (human edit latency >> generation time). MSDF is
   one-time per (font, glyph) and size-independent, so the only worry — a CJK
   glyph generated for the first time — is amortised at edit time, not on the hot
   path. A cold glyph that is somehow not ready at render time falls back to a
   one-frame placeholder, then repaints when the async fill lands (reusing the
   existing R2-repaint / `out_tex` ping-pong). A later optimisation may persist
   the atlas to the work dir (MSDF for a (font, glyph, sdf-res) is deterministic),
   amortising even first-encounter cost across sessions.

9. **Per-glyph animation v1 = Property Curves + a Text-Pass-internal stagger.**
   Whole-block transform/opacity animate through the existing Property Curve /
   Keyframe machinery (source-time anchored). Per-glyph motion is a phase-shifted
   (by glyph order) application of the same curves inside the Text Pass. Packaged
   preset animations (入场/出场/循环 templates) are deferred — no animation DSL in
   v1.

10. **`core` exposes a text-measurement API for the host.** Because shaping is in
    core, the host gets the text block's bounding box (and later per-glyph boxes
    for caret/selection) directly, to draw the selection box / 文本框 handles —
    without going through the render pipeline. Host-testable.

## Considered options

- **Android platform text (`Paint`/`StaticLayout` → Bitmap → texture).**
  Cheapest, free CJK/emoji/shaping/fallback, sufficient for *basic* subtitles
  (fork A). Rejected as the target because we chose 花字 (fork B): it gives no
  resolution-independent scaling and no clean per-glyph GL geometry. Still the
  right answer for an Android-only editor with no 花字 ambition.
- **Skia.** Bundles FreeType + HarfBuzz + a full GPU 2D engine. Rejected: we
  already own a GL Compositor + effect-shader substrate; Skia wants its own GPU
  canvas, so embedding it means two GPU rendering stacks fighting. We want the
  FreeType/HarfBuzz layer, not a second renderer.
- **Plain alpha-coverage bitmap atlas instead of MSDF.** Simpler, but crisp only
  near one size and weak for 花字 (描边/发光 need re-raster). Rejected: with B
  chosen, the bitmap path would be torn out and re-done as MSDF anyway.
- **Glyphs as first-class FramePlan render items.** Rejected (Decision #6).
- **Text rendered at synthesise time.** Violates ADR-0016's synthesise/execute
  split. Rejected (Decision #7).

## Consequences

- **`core` gains FreeType + HarfBuzz + msdfgen as dependencies**; `build-host`
  links them. The previously zero-third-party core is no longer so; the gain is
  host-testable shaping/layout/fallback/measurement.
- **`ClipDescriptor` grows `TextSpec text`**; a generalised stored-duration field
  serves both Freeze and Text Clip. JNI gains a `TextSpec` Kotlin data class with
  cached FieldIDs (ADR-0012 precedent).
- **ADR-0016 amended**: `ClipRenderItem.source` is `CachedFrame | TextSource`,
  and the executor learns one new case (run the Text Pass to produce the source
  texture). No new API surface in `get_frame_at`.
- **Text composes with transform/opacity/Clip Effects/transitions/export-parity
  for free**, exactly as Freeze did — the two-level seam keeps per-glyph work
  inside the Text Pass.
- **Emoji is unblocked, not built**: the colour-glyph seam is reserved in the
  Glyph Atlas + Text Pass; the colour-bitmap path lands after MSDF 花字.
- **App size grows** by the bundled CJK font (~16–20MB/weight) — the accepted
  price of device-invariant rendering.
- **A new core module** (text shaping/layout/fallback/measure + MSDF gen) sits
  beside `clip_time_map` / `render_plan_synth`, all host-tested; the Android
  Text Pass is the thin GL adapter.

## Open questions

- **MSDF generation cost on first encounter of a CJK glyph** — strategy decided
  (Decision #8: async fill at TextSpec commit + one-frame placeholder fallback,
  optional work-dir persistence). Remaining: confirm the worst-case spike on
  device and size the worker pool / placeholder behaviour.
- **Per-glyph animation richness** beyond order-stagger (per-glyph rotation
  pivots, 3D-ish flips) — revisit when preset templates land.
- **Caret / selection / in-place editing** geometry (per-glyph boxes) — the
  measure API reserves it but v1 only needs the block bound.
