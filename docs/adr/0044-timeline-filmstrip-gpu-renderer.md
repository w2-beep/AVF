---
status: proposed
amends: ADR-0013 (Scrub Cache / Proxy Frames — this generalises that cache's GPU machinery into a shared Texture Cache Core and adds a second, whole-timeline consumer), ADR-0042 (Preview Surface rebind — this adds a second engine-owned output Surface following the same model)
---

# Timeline Filmstrip: an engine-side GPU renderer over a shared Texture Cache Core

## Context

The host (AVF-Demo) draws a per-clip Filmstrip in its timeline. The v1 seam
(`ThumbnailProvider`) is a placeholder; the target is 剪映-parity: stretching /
zooming the strip stays smooth even across many clips. Measurement of 剪映 shows
the smooth "stretch" is cache-reuse + GPU composite, and its thumbnails are
GPU-decoded to textures and GPU-drawn — never round-tripped through CPU bitmaps.

A host-only path (Android `MediaMetadataRetriever` / `MediaCodec` → CPU bitmap →
Compose `Canvas`) works, but at parity scale it re-implements decode-to-texture,
FBO downscale, a texture LRU, and a GL renderer — all of which the engine already
owns and has tested:

- **Decode-to-texture off the playback path.** The Scrub Cache's fill source
  (ADR-0014) already decodes arbitrary `(clip, source-time)` to full-resolution
  GL textures across the whole timeline.
- **GPU downscale + upload.** `ScrubCache::enqueue_proxy_texture` FBO-downscales
  on a dedicated shared-EGL upload thread with **no GPU→CPU readback**.
- **Texture lifetime + LRU.** `CachedFrame` / `TextureLease` and the byte-budget,
  distance-from-center eviction (ADR-0015).
- **Textured-quad draw.** The Compositor's `clip_model_matrix` / `aspect_fit` /
  `draw_clip`.

The Scrub Cache even keeps a ~1/s sparse layer across the *whole* timeline
already — essentially the coarsest Filmstrip rung. What it does **not** fit is the
Filmstrip's *policy*: the Scrub Window keeps a dense band centred on the playhead,
whereas a Filmstrip needs whole-clip coverage for the **visible time range** at a
zoom-selected density (the Thumbnail Ladder).

## Decision

**Build the Filmstrip as an engine-side GPU renderer, host-driven, reusing the
engine's GPU/decode modules via a factored-out Texture Cache Core. Do NOT reuse
the Scrub Cache instance (its playhead-centred policy conflicts) and do NOT reuse
Proxy Frames as Filmstrip Thumbnails.**

1. **Texture Cache Core — reuse, don't extract.** Reading the code shows the
   `ScrubCache` class is *already* policy-free machinery: shared-EGL upload thread,
   FBO downscale (no readback), `TextureLease` lifetimes, byte-budget +
   distance-from-center LRU, keyed by `(clip_index, pts)`. Its "policy" — sampling
   density and dense region — lives OUTSIDE it, in `VideoTrack::fill_loop`; its
   math (`scrub_proxy_dims` / `scrub_eviction_distance` / …) is already the
   host-tested `core/scrub_cache_policy`. So the Filmstrip does NOT need an
   extraction or a class rename (which would be pure churn on tested, working GL
   code): it is a **second `ScrubCache` instance** — aliased `FilmstripCache` for
   readable call sites — with a Filmstrip fill/budget/eviction-center policy driven
   by the same fill loop. One copy of the GL/lifetime code, two instances, two
   policies. (A future uri-keyed variant for cross-clip / Freeze sharing can
   subclass or parameterise the key; deferred — clip-index keying is correct, just
   misses that one optimisation.)

2. **Filmstrip Surface.** Add a second engine-owned output window beside the
   Preview Surface: `set_filmstrip_surface(void*)` + `rebind_filmstrip_surface`,
   mirroring ADR-0042. GL stays a single owner in native.

3. **Host-driven layout — push, declarative, on-demand.** The host pushes a whole
   layout snapshot whenever pan / zoom / scroll changes (debounced for the fill,
   immediate for the draw): `set_filmstrip_layout(px_per_sec, clips[])` where each
   entry is `{ clip_id, x, w, y, h }` in Filmstrip Surface pixels. The engine
   already knows each clip's timeline placement / source-in / speed
   (`set_clip_layout`), so from `x/w + px_per_sec` it derives the visible
   source-time range per clip, picks the Ladder rung from `px_per_sec`, fills the
   Filmstrip Cache for that range, and tiles the textures into the Surface. The
   host writes no GL and computes no source-time; the engine knows no scroll math.
   No "track" concept crosses the boundary — clips carry their own `y/h`, so
   multiple tracks (main + PiP) fall out for free, and a Text Clip simply isn't in
   the list. Redraw is **on-demand** (invalidate on layout change or a newly
   filled Thumbnail), not a free-running loop; the current frame always tiles
   whatever is already cached so scroll/zoom is instant and refines behind.
   `pull` (engine calls back into the host per frame) is rejected — awkward across
   JNI into Compose.

4. **Stills reuse, not re-decode.** An Image Clip's Filmstrip is its one decoded
   picture tiled; a Freeze Clip's is the single source frame at its freeze pts —
   which shares a Filmstrip Cache key with the parent video (same `source_uri`,
   same time), so no duplicate decode.

5. **One decoder, two caches — reuse the gated fill sweep.** Do NOT spawn a second
   decode thread/source for the Filmstrip. MediaCodec hardware decoder instances
   are scarce (often 1–2 concurrent per codec/resolution), so a second always-on
   filler would contend with — or fail to open alongside — preview / playback /
   scrub. Instead, the existing `VideoTrack` fill sweep (`run_sweep`, a single
   fill-only `VideoTrackSource`) enqueues into BOTH caches in one pass: the Scrub
   Cache at its density and the Filmstrip Cache at the Ladder rung. The sweep's
   **"park while playing" gate stays** (fill runs only while paused/idle, B-strict
   — no lingering codec while `fill_active` is false): the strip shows already-
   cached Thumbnails during playback and refines when idle, matching 剪映. The
   sweep's dense-region input generalises from a single Scrub-Window center to
   **{playhead center} ∪ {visible time range}**, the latter supplied by the host
   layout (see AVF-Demo ADR-0007).

Because the engine decoder produces exact frames to textures, the "repeats within
a GOP at deep zoom" limitation of `MediaMetadataRetriever`'s keyframe-nearest mode
does not apply here — the Ladder can go sub-GOP without a keyframe cap.

## Design parameters (initial)

Tuning knobs, not load-bearing decisions — expected to be adjusted by measurement:

- **Thumbnail Ladder rungs** (source seconds between Thumbnails): `{4, 2, 1, 0.5,
  0.25}`. The host's `px_per_sec` (range 20–320 in the demo) selects the finest
  rung whose interval ≤ seconds-per-cell (≈ `cell_px / px_per_sec`, cell ≈ 64px),
  so cells don't visibly repeat.
- **Thumbnail texture long edge**: ~128px (covers a hidpi ~48–64dp track band);
  ≈ 37KB RGBA each.
- **Filmstrip Cache byte budget**: 64MB, separate from the Scrub Cache's 512MB so
  the two never compete. ≈ 1700 Thumbnails — far more than a screenful. Eviction
  reuses the Texture Cache Core's byte-budget LRU, ranked by distance from the
  visible-range center.

## Render surface bring-up (implemented in two phases)

- **FilmstripRenderer** (`filmstrip_renderer.{h,cc}`) owns a dedicated render
  thread and a window-capable ES3 context that **shares** objects with the
  Compositor's sink context, so the thread can bind Filmstrip Cache textures
  (GL_TEXTURE_2D in the shared group) with no copy. Its window EGLSurface
  lifecycle mirrors `AndroidGLVideoSink`: host setters only stash + wake; the
  render thread creates/destroys the `eglCreateWindowSurface` and holds an
  `ANativeWindow` ref (acquire on set, release on adopt/detach). It does **not**
  `eglTerminate` the shared display.
- **Ownership**: the Compositor owns the `FilmstripRenderer`, starts it in
  `start_pumps` (once the shared EGL handles are known) and re-applies any window
  the host set earlier, and stops it first in `close()` (before the shared
  context / tracks it samples are torn down). Fan-out is
  `Editor::set_filmstrip_surface / rebind_filmstrip_surface` →
  `Compositor::set_filmstrip_surface` → renderer; a pre-`prepare()` window is
  stashed on the Editor and replayed in `setup_compositor`, exactly like the
  Filmstrip *view*.
- **Phase 2a (done)**: the whole pipeline (host `Surface` → JNI → engine GL →
  present) with the renderer only `glClear`-ing a debug colour — de-risks the
  second GL window + Compose surface + lifecycle before any tiling.
- **Phase 2b (next)**: tiling — per-clip rects from the host drive
  FilmstripCache lookups + textured quads.
- **Host surface type — Embedded, NOT a z-ordered SurfaceView**: the host embeds
  the Filmstrip Surface as an `AndroidEmbeddedExternalSurface` (TextureView-level,
  IN-APP composited), per AVF-Demo ADR-0007 §1 — **not** a `SurfaceView` with
  `setZOrderOnTop(true)`. Rationale (learned in bring-up): a SurfaceView is an
  independent SurfaceFlinger layer with its own buffer stream, so the engine's
  thumbnails and the Compose overlay (ruler / selection / playhead) are paired per
  frame by the system on differing, wobbling latencies and visibly **jitter**
  against each other during scrub/playback. An Embedded surface composites into the
  SAME window buffer as the Compose overlay, so their relative position is welded
  and presents atomically (the TextureView's ~1-frame lag is a stable offset, not
  jitter). Engine `eglCreateWindowSurface` works identically on either surface, so
  this is a host-only choice. Draw order / touch: the Embedded surface sits BEFORE
  the gesture Canvas in the Box, so it draws underneath (selection border + playhead
  line stay on top) and the Canvas — last, on top — keeps all pointer input.
  (Bring-up Phase 2a used a bare SurfaceView to de-risk the second GL window fast;
  Phase 2b tiling landed on it, but it was then switched to Embedded to kill the
  cross-layer jitter — the deviation from ADR-0007 that the SurfaceView note above
  had introduced.)

## Addendum — Double-buffer anchor (re-anchor without flash)

The band model above renders one Filmstrip Band per Filmstrip Anchor and lets the
host translate it under the playhead (AVF-Demo ADR-0007). That is jitter-free
*within* a band, but a **re-anchor flashes**: the host's translation flips to the
new anchor instantly (one Compose frame) while the engine re-tiles the band a beat
later, so for the gap between them the on-screen Thumbnails are shifted by
`(newAnchor−oldAnchor)·px_per_sec`. This is fundamentally a lockstep problem — the
engine's `eglSwapBuffers` and the host's Compose frame are two independent
producers to one display, so on a single surface the mismatch can be shrunk (to
~1 frame with a completion signal) but never proven to zero.

**Decision: true double-buffer across two Filmstrip Surfaces, host-owned.**

- **Two renderers, two surfaces.** The Compositor owns `FilmstripRenderer[2]`, each
  bound to its own host `AndroidEmbeddedExternalSurface` and its own render
  thread/window ES3 context (both still *share* the sink context, so the one
  Filmstrip Cache's textures are visible to both with no copy). One is *displayed*,
  the other is the *spare* the next anchor is pre-rendered into.
- **Per-target anchor.** `film_center_ns` becomes `film_center_ns[2]`; each
  renderer's frame builder reads its own index. Surface/anchor setters carry the
  index: `set_filmstrip_surface(k, window)`, `set_filmstrip_anchor(k, centerUs)`
  (the latter replaces the single global `set_filmstrip_center`, which fanned out
  to one renderer). `set_filmstrip_view(lo, hi, pps)` stays single — there is one
  Filmstrip Cache, and the host passes the **union** of both bands' ranges so the
  spare's leading margin is decoded before the swap and the displayed band is never
  evicted out from under itself.
- **Anchor Presented callback.** After `eglSwapBuffers`, when the presented anchor
  *changes*, the renderer up-calls `onFilmstripAnchorPresented(anchorUs)` on its GL
  thread (via `AttachCurrentThread`, mirroring `onFirstFrameRendered`). The builder
  returns the anchor it actually tiled so the renderer knows what it presented.
- **Engine stays dumb; the host owns the state machine and the atomic swap.** The
  swap must flip *both* which surface is visible *and* its translation basis in one
  Compose recomposition, which can only happen host-side (ADR-0007). The engine
  only renders "anchor X into surface k" and reports "presented X".

Why two surfaces and not the ~1-frame single-surface variant: the visible time
range is identical for both bands at the swap instant (same clip, same cache), so
if the new band is already presented into the spare, the host can reveal it +
retarget its translation in the *same* frame it hides the old one — the visible
pixels are byte-identical across the swap, so it is provably flash-free. The single
surface cannot pre-hold the new band, so its texture-swap and the host's
translation-swap always land on different frames. Cost paid: a second Filmstrip
Surface buffer (~2× that surface's memory) and the indexed API.

## Addendum — Image Clip thumbnails and the Overlay Filmstrip Band

Two follow-ons to the double-buffer band. Both were anticipated by Decision §3/§4
("clips carry `y/h`, multiple tracks fall out for free"; "an Image Clip's Filmstrip is
its one decoded picture tiled") but deferred when the first band shipped main-track-only.

### Image Clips — decode once on the fill thread, not the Compositor's live texture

Wiring Decision §4 revealed two constraints that rule out reusing the Compositor's
`ImagePass` texture:

1. The Compositor only decodes the image for the clip **active under the playhead**
   (`inject_image_frames`, gated on `clip_active_on_grid`). Off-playhead images are
   never decoded, so a Filmstrip reading the Compositor's ImagePass cache would leave
   every not-yet-scrubbed image blank — exactly what a Filmstrip must not do.
2. The Compositor's `image_pass_` lives on the Compositor render thread / FBO context;
   the Filmstrip fill sweep runs on `VideoTrack::film_fill_loop` with its own context.
   Touching that texture cross-thread/context is unsafe.

**Decision: the fill sweep owns its own `ImagePass` and decodes each Image Clip once
into the Filmstrip Cache.** The sweep visits every clip regardless of playhead — the
right driver. For an `is_image` clip it decodes via a fill-thread ImagePass (reusing the
ImagePass code: stb decode + premultiply + GL upload + downscale-to-max-tex), then
`enqueue_proxy_texture(ci, source_in, …)`. Because an Image Clip is placed with
`PlacedClipMap::freeze`, `source_at_timeline` is a constant `source_in`, so this is
exactly the Freeze shape: one Thumbnail keyed at `source_in`, tiled across the whole
span, and the ladder-reuse skip makes it decode only once. The render path
(`filmstrip_sample`) needs **no change** — it never special-cased stills; images were
blank only because the fill side skipped them (`injected_still → continue`). The sweep's
skip now branches: **Text stays skipped** (no picture), **Image decodes-once**. Cost:
one stb decode per image on a background thread (cached), independent of — and duplicate
to — the Compositor's preview decode (accepted: once per image, off the hot path).

### Overlay / PiP — one Overlay Filmstrip Band, not one band per lane

PiP (ADR-0006) puts media on up to `MAX_OVERLAY_LANES` (=3) Overlay lanes. A
band-per-lane would be `2×lanes` surfaces (each double-buffered) + 2 for the main track
— surfaces / EGL contexts / TextureViews that scale with lane count and multiply the
host state machine.

**Decision: a single Overlay Filmstrip Band (double-buffered = 2 surfaces) spans the
WHOLE overlay region; the engine tiles each overlay track's clips into it at
`(x = time, y = lane row)`.** `FilmstripQuad` already carries `dst_x/dst_y/dst_w/dst_h`;
the Main Band fixes `dst_y=0`, the Overlay Band offsets by the clip's lane row. Total
Filmstrip surfaces stay constant at **4** (main A/B + overlay A/B) regardless of lane
count. Each Overlay lane is already its own engine `VideoTrack` with its own Filmstrip
Cache + gated fill sweep, so the **decode side is unchanged** — only the render/tiling
side gains the Overlay Band (and the Image-Clip branch above applies to overlay images
too).

- **Horizontal (time) sync is by shared transform, not a shared surface.** Both bands
  run off the same `px_per_sec` and anchor logic; the host feeds both the same
  `scaleX/translationX`, so zoom/scroll stay lockstep. A late re-tile on one band
  differs only in sharpness, never position (same as the main band's zoom-settle today).
- **Vertical is independent.** The main track is pinned; the overlay lanes scroll
  (`laneScrollPx`), so the Overlay Band's vertical scroll is a host `translationY` on its
  surface pair. This vertical divergence is *why* the two are separate surfaces rather
  than one tall unified surface: a unified surface could not be simultaneously pinned on
  top and vertically scrolled below without a per-frame re-tile.
- **Indexed API grows a band dimension.** `set_filmstrip_surface(k,…)` /
  `set_filmstrip_anchor(k,…)` generalize from `k ∈ {0,1}` (two buffers of one band) to a
  (band, buffer) address — Main buffers `{0,1}`, Overlay buffers `{2,3}` — plus a
  per-lane `y/h` layout push for the Overlay Band (reconnecting Decision §3's per-clip
  `y/h`, scoped to the Overlay Band; the host owns lane layout, the engine owns tiling).

## Considered options

- **Host-only CPU filmstrip (`MediaMetadataRetriever`/`MediaCodec` → CPU bitmap →
  Compose Canvas).** Simplest, fully self-contained, and its *stretch* is already
  fast (cache reuse + HWUI GPU composite). Rejected as the parity target because
  GPU-decode throughput/memory at scale is the whole point of "align with 剪映",
  and it duplicates mature engine code. Retained as the fallback behind the
  `ThumbnailProvider`/`ThumbnailSource` seam for low-end or decode-failure cases.
- **Reuse the Scrub Cache instance directly.** Tempting — it already holds a
  whole-timeline sparse layer. Rejected: the Scrub Window fill/eviction is
  playhead-centred and would fight the Filmstrip's visible-range, whole-clip
  policy; coupling the two makes both harder to reason about.
- **Add a "filmstrip mode" to the Scrub Cache** rather than extracting a core.
  Rejected: two policies in one class pollute its single responsibility.
- **Host GL sampling engine textures via shared EGL.** Cross-language GL sharing;
  more fragile than letting the engine own all GL and just present a Surface.
- **A dedicated always-on Filmstrip decode thread/source.** Cleanest separation of
  concerns, but risks MediaCodec instance exhaustion and steals decode from
  preview. Rejected in favour of sharing the one gated fill sweep (Decision §5).

## Consequences

- This turns a host UI feature into an **engine feature**: new public API
  (`set_filmstrip_surface` + a `render_filmstrip(layout)` entrypoint), a second GL
  output surface and its rebind lifecycle, and the Texture Cache Core extraction.
- The Scrub Cache refactor is behaviour-preserving: it is the core + today's
  policy. Its tests should pin that no behaviour changed.
- The host Timeline moves from a pure Compose `Canvas` to a Filmstrip Surface
  layer + Compose overlay (see AVF-Demo ADR-0007).
- Async arrival needs no host redraw plumbing: the engine draws the Filmstrip
  Surface continuously, so newly-filled Thumbnails simply appear.
