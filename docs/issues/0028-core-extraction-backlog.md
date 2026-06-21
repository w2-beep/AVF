# Core-extraction backlog (pure-logic → `core/`, host-testable)

> **Status: tracking.** This records the "push pure platform logic into `core/`
> so it is host-testable" effort (feature-workflow step 2). The **Tier A** batch
> below is **done**; **Tier B/C** are registered here, deliberately **not** done
> yet (lower value, or extracting would pessimize a hot path / add churn for
> little gain). Pick them up opportunistically when touching the surrounding
> code.

## Criterion (what qualifies)

A candidate must be all three:

1. **Pure** — a function of its inputs only; no GL / codec / thread / IO state.
2. **Subtle or duplicated** — arithmetic worth a regression test, or copy-pasted
   in ≥2 places (DRY).
3. **Non-pessimizing** — extraction must not deoptimize a per-tick / per-sample
   hot path (e.g. forcing an O(n) copy where a `std::map` lower_bound was O(log n)).

## Tier A — DONE

Each shipped as `core/<module>` + `tests/test_<module>.cc` (host) with the
platform layer reduced to a thin adapter:

- `core/pcm_convert` — raw PCM sample-format → S16LE (was inline in
  `AndroidAudioDecoder`).
- `core/audio_time` — frame↔ns conversion (was copy-pasted in
  `audio_track_source` / `audio_track` / `mixer`).
- `core/decode_ahead_ring` — preview pump decode gate / front eviction /
  hold-last + bracketed pick (`VideoTrackPump`).
- `core/preview_sample_policy` — Compositor exact/proxy/hold-last/cold/black
  choice (`Compositor::sample_composite`).
- `core/scrub_cache_policy` — proxy downscale dims, source→timeline map,
  eviction distance + ranking (`ScrubCache`).
- `core/scrub_fill_plan` — dense/coarse cadence, dense-window overlap, reseed
  hysteresis (`VideoTrack` fill sweep).
- `core/segment_running_time` — rate-aware PTS↔running-time / position
  (`AndroidGLVideoSink`).
- `core/audio_pll` — audio-master PLL origin / grace / slew-vs-resync
  (`AndroidGLVideoSink::apply_audio_pll_`).
- `core/audio_block_math` — stretch pre-roll geometry, speed-scaled frames,
  clip-boundary trim, per-clip gain (`AudioTrack`).

## Deepen pass — per-feature sweep (DONE)

A second round applied feature-workflow step 3 (deepen) + step 4 (dual-axis
review) to each shipped feature. New `core/<module>` + `tests/test_<module>.cc`:

- `core/track_source` — source-time clamp (DRY video+audio) + post-seek frame
  landing (latest≤T / near-future-first tolerance / reject-distant / stale-frame)
  for `VideoTrackSource`/`AudioTrackSource` (ADR-0002/0004).
- `core/timeline_validate` — multi-clip `source_out` + Speed-aware overlap rules
  and `normalize_track_id` (was inline in `Editor::build_timeline_inputs`,
  duplicated id default with `Compositor`; ADR-0003).
- `core/layout_rect` — normalised dst_rect → GL pixel viewport (clamp, full-screen
  test, y-flip rounding) from `Compositor::blit_2d_to_rect` (ADR-0024/0016).
- `core/mux_interleave` — bounded-lead-window interleave gate, was duplicated in
  3 sites of `FfmpegMuxSink` (ADR-0009).
- `core/playback_clock` — the preview `timeline_loop` pacing decisions
  (grid snap, tick advance + late-drop catch-up, master-clock warmup hold,
  EOS stop) from `Editor::Impl::timeline_loop`, previously only verifiable
  on-device against a live audio clock (P1; ADR-0003/0006).
- `core/project_resolution` — the canvas-sizing rule (top-most non-black
  source dims) that `Compositor::ensure_fbo` and `Compositor::synthesise_plan`
  must agree on; was duplicated in both. Placeholder until the explicit
  Project Resolution API lands — see note below (P2; ADR-0016).

### P2 — Project Resolution (ADR-0016) — LANDED

The explicit **Project Resolution API is now implemented**: the composition
canvas is a project-level property (`Editor::set_project_resolution(w, h)`), no
longer derived from the source video. `core/project_resolution` is now
`resolve_project_resolution(set_w, set_h)` — explicit when both dims > 0, else a
fixed default (**720×1280**, portrait mobile-first; revisit when a caller needs
another default). The Editor pushes it to the preview Compositor at `prepare()`
and to the export Compositor via `ExportSession`, so Preview and Export
composite at one identical canvas; the encoder resolution (`ExportConfig`) may
differ and the composite is resampled into it (`aspect_fit`).

This supersedes the earlier frame-derived placeholder (`pick_canvas_size` over
top-most non-black source dims) — that rule and its `CanvasSource` view are
removed. The "first added clip's source dims" default from the ADR was dropped
in favour of a fixed default because source dims are not known without decoding
(no probe API; `VideoTrackSource` exposes no width/height until a frame lands).

- `core/frame_pool_policy` — the decoded-frame GL cache's pure decisions: PTS
  selection (latest≤T / exact / after / has-after) and capacity + texture-reuse
  (FIFO-front eviction). Was inline in `GlFrameCache`, which now keeps only GL
  texture/SurfaceTexture lifecycle (P3; ADR-0002/0004).
- `core/render_plan_synth` — the per-frame *what-contributes* policy behind
  `Compositor::Impl::synthesise_plan`: gate order (black/empty → gap/past-end →
  zero-opacity), active-clip scan, opacity clamp, Effect Track span time+scope
  matching, and canvas sizing. Returns index picks + per-track gate reasons from
  a neutral snapshot (clip placements + opacity, span timings, Project
  Resolution), free of GL/`CachedFrame`. `Compositor` is now the Adapter that
  hydrates `FramePlan` by index and logs gate transitions. This also subsumed the
  compositor's own `active_clip_at` scan (see Tier C). ADR-0016.

Confirm-only (no extraction warranted — pure logic already covered or genuinely
platform-bound): **0005** per-clip A/V demux (FFmpeg/MediaCodec-bound; the
testable seek/clamp decisions already live in `core/track_source`+`audio_time`);
**0012** effect params (param-keyframes not implemented; the value-or-default
merge is GL-coupled and below the bar); and the **Tier-A-covered** features
(0011/0015/0020/0006/0007/0013/0014/0017/0018/0001/0004).

## Tier B — registered, not done

- **`mixer` soft limiter** — `soft_limit(float)` in `src/platforms/android/mixer.cc`
  is a pure audio soft-clip curve applied after summing tracks. Clean pure win
  (`core/audio_soft_limit` + table-of-values test). Low risk; deferred only to
  keep the current batch bounded. *Good first opportunistic pickup.*

- **f32 → S16LE rounding unification** — the float-sample → int16 clamp/convert
  exists in 3 places with **2 different roundings**: `editor.cc` (preview audio
  feed) and `core/pcm_convert` (F32LE path) use symmetric `lrintf(x*32767)`;
  `export_session.cc` uses asymmetric full-range (`*32768` on negatives). A single
  `core/audio_convert::f32_to_s16` would be a clean DRY win, BUT unifying the
  rounding would change exported audio LSBs — a behavior change, not a pure
  refactor. Pick up as a deliberate (tested) behavior decision, not a deepen step.
- ~~**`GlFrameCache` GL/policy split**~~ — **DONE (P3)**, see deepen pass below.
  The pool *policy* (PTS selection + capacity/reuse) is now
  `core/frame_pool_policy`; `GlFrameCache` keeps only GL lifecycle. GOP-aware
  eviction (ADR-0002) remains future work — the current FIFO-front rule is what
  the core captures.

## Tier C — registered, not done (low value)

- **`find_clip_at` / `next_clip_after`** — the same linear "first clip whose
  `placed.contains(t)`" / "first clip starting after t" scan was duplicated in
  `video_track.cc`, `audio_track.cc`, and `compositor.cc`. `compositor.cc`'s copy
  (`active_clip_at`) is now gone — folded into `core/render_plan_synth`'s
  `active_clip_index`. The remaining `video_track.cc` / `audio_track.cc` copies
  still operate over each file's own `ClipRt` type (or a small projected view), so
  consolidating those two is awkward for little payoff. Revisit if a third
  behaviour (e.g. clip-at-or-before) is needed.

## Explicitly kept in the platform layer (with rationale)

- **`ScrubCache::lookup_directional`** — the `lower_bound`/`upper_bound` +
  opposite-side fallback runs directly on the resident `std::map` every
  composition tick during a scrub. Extracting to a `core` function over a sorted
  array would force an O(n) key copy per call to deoptimize an O(log n) lookup.
  Fails criterion 3.
- **`ScrubCache::evict_locked` snapshot/sort** — the *ranking* comparator and the
  distance/timeline metric are already in `core/scrub_cache_policy`; the snapshot
  build + erase loop stays platform-side because it mutates the live `std::map`.
