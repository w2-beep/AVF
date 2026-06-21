# Scenario matrix — how a new feature avoids breaking the old ones

Every feature must coexist with **playback, seek, step, export, resolution
change, aspect preservation, EOS, multi-track, effects, opacity** and now
**transitions**. Re-deriving that whole list by hand for each feature does not
scale. This page makes the burden mechanical instead:

1. **Each scenario's decision lives in ONE pure core** (`include/avf/core/*`,
   no GL, no platform). The decision is therefore host-testable in milliseconds.
2. **Preview and Export share that core** (both drive the same `Compositor` +
   `synthesise_render_plan`), so "does it also work in export?" is a structural
   guarantee, not a question — *as long as you don't fork the logic*.
3. **The cross-cutting invariants are asserted by a sweep test**
   (`tests/test_scenario_matrix.cc`) so "did I break seek / a prior position?"
   is a red/green light, not manual reasoning.

> The one place with **no** host coverage is the executor
> (`src/platforms/android/compositor.cc`, `#if __ANDROID__`). That is exactly
> where this project's two worst recent bugs lived (transition decode stall;
> frozen-frame texture lifetime). **Standard: the executor stays a thin GL
> adapter. Any branchy decision belongs in a core below, with a test.**
>
> Applied example: "which frozen frames to prewarm for the transitions" used to
> be a loop inside `compositor.cc`; it is now `plan_prewarm_targets` in
> `render_plan_synth`, host-tested in `test_scenario_matrix`. The executor only
> resolves track ids → indices and decodes each returned target.

## The matrix

| Scenario axis | Owning pure core | Host test | Invariant it guards |
|---|---|---|---|
| Which tracks/clips contribute this frame (play/seek/step all sample this) | `render_plan_synth` | `test_render_plan_synth`, `test_scenario_matrix` | gates index-aligned; input z-order preserved; opacity ∈ (0,1] for kept |
| Exact vs proxy vs hold-last frame (play vs seek vs step differ HERE, not in synthesis) | `preview_sample_policy` | `test_preview_sample_policy` | bracketed / EOS / tolerance choice |
| Speed remap + clip placement on the timeline | `placed_clip_map`, `clip_time_map` | `test_placed_clip_map`, `test_clip_time_map` | timeline↔source mapping at any Speed |
| Seek responsiveness (scrub cache fill / evict) | `scrub_cache_policy`, `scrub_fill_plan` | `test_scrub_cache_policy`, `test_scrub_fill_plan` | byte budget, sliding window |
| Canvas size (resolution change) | `project_resolution` | `test_project_resolution` | default / first-clip resolve |
| Per-render aspect preservation | `aspect_fit`, `layout_rect` | `test_aspect_fit`, `test_layout_rect` | fit within dst rect, no distortion |
| Timeline validity (overlap / abut / transition fit / **no-ripple**) | `timeline_validate` | `test_timeline_validate` | adjacency + transition window fits each half |
| Decode-ahead / EOS / frame pool | `decode_ahead_ring`, `frame_pool_policy` | `test_decode_ahead_ring`, `test_frame_pool_policy` | ring bounds, EOS hold-last |
| Audio mix / silence / timing / drift | `audio_mix_plan`, `audio_block_math`, `audio_time`, `audio_pll` | matching `test_audio_*` | block math, silent fill, PLL |
| Transitions (boundary, frozen frame, progress) | `render_plan_synth` (+ `transition.h`) | `test_render_plan_synth`, `test_scenario_matrix` | no-ripple, symmetric window, live-selection unchanged |
| **Preview == Export** | *structural*: one `Compositor` + one `synthesise_render_plan` | `test_scenario_matrix` (sweep is path-agnostic) | same `RenderPlanPick` for the same timeline |

## New-feature checklist

Run down this list instead of re-imagining every scenario:

1. **Where is the decision?** Put the branchy logic in a `core/` pure module
   (no GL / no `CachedFrame` / no platform). Add host tests next to its peers.
   If you find yourself adding an `if` to `compositor.cc`, ask whether it is a
   *decision* (→ core) or genuinely *GL plumbing* (→ stays, but dumb).
2. **Add a row to the matrix above** (axis → core → test). If no row fits, your
   feature introduces a new axis — say so explicitly.
3. **Run the sweep** (`test_scenario_matrix`). Does the feature change
   live-clip selection or track coverage at any prior position? If yes and that
   was *not* the intent, you just rippled an old scenario — fix it. If it *was*
   the intent, change the invariant deliberately and note why.
4. **Preview & Export:** implemented once on the shared `Compositor`? No forked
   preview-only / export-only branch? (Forking is how parity rots.)
5. **New invariant?** Encode it as an assertion or a test that fails loudly —
   not prose. (e.g. "the composite path never decodes" → a debug assert; "total
   duration unchanged" → a sweep assertion.)
6. **ADR** for the decision + trade-offs; **CONTEXT.md** for any new term.

## The sweep, concretely

`test_scenario_matrix.cc` parametrises the playhead across the whole timeline
and asserts, at *every* position:

- structural validity (gates aligned, z-order preserved, opacities clamped,
  transition fields self-consistent);
- the **anti-ripple property**: adding a Transition does not change which clip
  is live or whether a track is kept at any position — i.e. the feature does not
  disturb the pre-transition behaviour of any frame.

That second assertion is the template: a new feature proves it is *additive*
over the existing scenarios by leaving the sweep green, rather than by you
checking each scenario in your head.
