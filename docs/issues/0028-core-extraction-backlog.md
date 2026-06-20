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

## Tier B — registered, not done

- **`mixer` soft limiter** — `soft_limit(float)` in `src/platforms/android/mixer.cc`
  is a pure audio soft-clip curve applied after summing tracks. Clean pure win
  (`core/audio_soft_limit` + table-of-values test). Low risk; deferred only to
  keep the current batch bounded. *Good first opportunistic pickup.*

## Tier C — registered, not done (low value)

- **`find_clip_at` / `next_clip_after`** — the same linear "first clip whose
  `placed.contains(t)`" / "first clip starting after t" scan is duplicated in
  `video_track.cc`, `audio_track.cc`, and `compositor.cc`. A DRY helper would
  need to operate over each file's own `ClipRt`/`PerTrack` type (or a small
  projected view), so the consolidation is awkward for little payoff. Revisit if
  a third behaviour (e.g. clip-at-or-before) is needed.

## Explicitly kept in the platform layer (with rationale)

- **`ScrubCache::lookup_directional`** — the `lower_bound`/`upper_bound` +
  opposite-side fallback runs directly on the resident `std::map` every
  composition tick during a scrub. Extracting to a `core` function over a sorted
  array would force an O(n) key copy per call to deoptimize an O(log n) lookup.
  Fails criterion 3.
- **`ScrubCache::evict_locked` snapshot/sort** — the *ranking* comparator and the
  distance/timeline metric are already in `core/scrub_cache_policy`; the snapshot
  build + erase loop stays platform-side because it mutates the live `std::map`.
