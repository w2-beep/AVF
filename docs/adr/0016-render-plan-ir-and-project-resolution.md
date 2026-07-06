---
status: accepted
amends: ADR-0008 (Compositor blend path), ADR-0010 (Effect Track application)
---

# RenderPlan IR + Project Resolution: one path through the Compositor

## Context

ADR-0008 introduced the multi-track `Compositor` with a `composite()` blend path
that applies, per frame: each active track's clip-effects → `blit_2d_to_rect`
(applies `dst_rect` + opacity) → track-scoped Effect Track spans → global
Effect Track spans (ADR-0010). All of this is implicit — a fixed sequence of
function calls inside one C++ method.

Two real problems with that shape:

1. **A single-track fast path bypasses `composite()`.** When only one track has
   an active frame at T, `get_frame_at` and `advance_to` short-circuit and
   return that track's frame directly. This skips `blit_2d_to_rect`, so
   **per-clip Layout (`dst_rect`) and opacity are silently ignored** for any
   single-track timeline. A clip set to `{0, 0, 0.5, 0.5}` renders fullscreen.
2. **Output canvas size is not a single thing.** Preview composes at the source
   resolution of the first track's frame; Export composes at the encoder's
   configured resolution. So a Layout authored against Preview drifts when
   Export uses a different resolution. The two paths are *almost* identical
   but not bit-identical, and the difference is structural, not a bug to patch.

Beyond the bug: the planned next features — transitions (multiple clips
contributing to one timeline-time on one track), keyframable transforms
(scale/rotate/translate/anchor on Layout), per-clip blend modes — all want to
add something to the per-frame rendering description. Adding each one as a
new branch inside `composite()` makes that method the union of every feature.

## Decision

Introduce a per-frame **RenderPlan** intermediate representation (see
CONTEXT.md) that the Compositor synthesises from current timeline state and
then executes. There is one path; the single-track fast path is removed.

### IR shape

```cpp
struct ClipRenderItem {
    CachedFrame source;                    // pulled at synthesis time
    std::vector<EffectInstance> effects;   // clip effects, applied before layout
    DstRect layout;                        // normalised to project resolution
    float opacity{1.0f};
};

struct TrackRenderItem {
    std::vector<ClipRenderItem> clips;        // size 1 normally; ≥2 during a transition
    std::vector<EffectInstance> track_fx;     // track-scoped Effect Track spans
                                              // applied to the track's unified output
};

struct FramePlan {
    int out_w, out_h;                       // Project Resolution
    ClockTime grid_t;                       // composition-rate grid time
    std::vector<TrackRenderItem> tracks;    // bottom→top in z-order
    std::vector<EffectInstance> global_fx;  // global Effect Track spans
};
```

Decoded frames are pulled during synthesis, not deferred. Tracks with no
contributing clip at T drop out (no `TrackRenderItem` produced); the executor
treats an empty plan as black.

### Synthesise → Execute split

`Compositor::get_frame_at(T)` and `Compositor::advance_to(T)` both:

1. **Synthesise** a `FramePlan` at `T`, including pulling each track's
   `CachedFrame` for that grid time.
2. **Execute** the plan against the Compositor's GL context, returning the
   composited frame.

Synthesis is pure data assembly + frame pulls; execution is the only place GL
shaders are dispatched. They run on the same thread (the existing render
thread); the split is internal, not a thread boundary.

### Project Resolution

The timeline gets a single output resolution that both Preview and Export
honour. `FramePlan::out_w` / `out_h` carry it; Layouts are normalised against
it. The Export encoder's own resolution is allowed to differ — the encoder
resamples — but the *composition* (where each Layout sits, how Effects scale)
is always evaluated at Project Resolution. So Preview and Export produce
frame-identical pixels regardless of encoder resolution.

When the API caller does not set Project Resolution, default to a fixed
canvas. Composition Rate is treated the same way: project-level, used by both
Preview and Export.

> **Implementation note (landed).** Project Resolution is exposed as
> `Editor::set_project_resolution(w, h)` and carried on the Compositor
> (`set_project_resolution`), pushed at `prepare()` (preview) and through
> `ExportSession` (export). The unset default is a **fixed 720×1280**, NOT the
> first added clip's source dimensions: source dims are not available without
> decoding (no probe API — `VideoTrackSource` exposes no dimensions until a
> frame lands), so a content-derived default would require either eager probing
> at `add_clip`/`prepare` or a lazy first-frame lock. A fixed default keeps the
> canvas a pure project property, independent of any source. The resolution
> rule lives in `core/project_resolution::resolve_project_resolution`.

### Executor short-circuits, not API short-circuits

The executor MAY skip intermediate FBOs when a `TrackRenderItem` has exactly
one clip with no clip effects, no track-scoped effects, and a layout covering
the full canvas at opacity 1. But the API never does — `get_frame_at` always
synthesises and executes. Optimisation is the executor's private business.

### Stays inside the Compositor

The RenderPlan and its Render Nodes are Compositor-internal data, operating
on GL textures, executed synchronously per pull. They are NOT integrated with
AVF's push-based Pipeline framework. The Pipeline still owns the final stream
out to the encoder/sink; the Compositor's executor produces one
`CachedFrame` per pull and hands it off at the boundary.

## Considered options

- **Patch the single-track fast path to also apply Layout.** Trivial fix for
  the immediate `dst_rect` bug, but leaves `composite()`'s "implicit sequence
  of function calls" structure untouched, so transitions / keyframable
  Layouts / per-clip blend modes each become new branches inside `composite()`.
  Rejected because we will pay for the IR within the next two features anyway.
- **Implement RenderPlan as helper method chains (no explicit data
  structure).** `synthesise` returns void and calls executor methods directly
  via a context object. Smaller diff, but no inspectable artifact between
  "what to draw" and "how to draw it" — can't unit-test plans, can't dump
  them, can't reason about a frame without running it. Rejected.
- **Use AVF's push-based Pipeline framework as the rendering DAG.** Tempting
  because both are "ordered processing units". Rejected: the Pipeline is
  push-based with buffered queues for asynchronous decode/encode pacing; the
  Compositor's per-frame render is pull-based and synchronous, with no
  buffering between operations and no cross-element threading. Forcing it
  into the Pipeline would mean either (a) collapsing all render work into a
  single Pipeline element (so the framework gives us nothing) or (b) a
  per-frame element graph rebuild — which is what the RenderPlan IR already
  is, minus the Pipeline overhead.
- **Per-track FBO always (no executor short-circuit).** Simpler executor,
  but a single-clip / no-effects track pays for an extra FBO blit per frame.
  Rejected because the short-circuit conditions are local to the executor
  and cheap to check.
- **Source resolution drives canvas (status quo for Preview).** Easy when
  there's one clip but ambiguous when tracks have different source
  resolutions. The current "first track's frame" rule is an arbitrary tiebreak.
  Rejected in favour of explicit Project Resolution.

## Consequences

- **`dst_rect` works in single-track timelines.** This is the original bug.
- **Preview and Export are pixel-identical at Project Resolution**, regardless
  of encoder resolution choice in Export.
- **Transitions, keyframable Layout, per-clip blend modes** all extend
  `ClipRenderItem` / `TrackRenderItem` schemas; the executor learns one new
  case each. They do not require new API surface or new code paths in
  `get_frame_at`.
- **`composite()` and the single-track fast path are deleted** in favour of
  `synthesise_plan` + `execute_plan`. The behavioural baseline for `execute_plan`
  is "exactly what `composite()` did, plus Layout/opacity in the
  formerly-single-track case".

  > **Implementation note (landed).** The branchy *what-contributes* part of
  > `synthesise_plan` (black/empty gate, gap/past-end gate, zero-opacity gate,
  > Effect Track span time+scope matching, canvas sizing) is a host-tested core
  > Module: `core/render_plan_synth` (`synthesise_render_plan`). It consumes a
  > neutral snapshot (per-track clip placements + opacity, span timings, Project
  > Resolution) and returns index picks + per-track gate reasons, free of GL and
  > `CachedFrame`. The Android `Compositor` is the Adapter: it builds the inputs,
  > runs the policy, then hydrates the `FramePlan` by attaching textures / Layouts
  > / `EffectInstance`s by index. Tests: `tests/test_render_plan_synth.cc`.
- **Layouts authored before this ADR change meaning** when project resolution
  differs from source resolution. Migration: there is no persisted timeline
  format yet; demo callers re-run.
- **One internal IR sits between API and GL.** A future debugging surface
  (dump plan, replay plan, diff two plans) becomes a one-day feature on top
  of an explicit data structure, not a refactor.
- **`execute_plan` ends with a producer-side GPU barrier.** The Compositor's
  GL context and the AndroidGLVideoSink's render-thread GL context share an
  EGL display + config; the sink samples the composite output directly. GL
  has no implicit ordering between commands queued on different contexts, so
  a bare `glFlush` after the FBO writes is not enough — the sink can hit the
  GPU between our `glClear` and our last blit and sample a partially-
  cleared FBO (observed as random "flash black", including a rare
  all-tracks-black moment). `CompositorFbo::end` therefore calls
  `glFinish`. Cost is ~0.3ms / frame on the current Preview workload (2
  tracks, 540×960, 30fps), which is below cadence noise; if a heavier
  workload makes the stall visible, upgrade to an `EGL_KHR_fence_sync`
  handed across `present_external_2d`.
- **The composite output texture is double-buffered (ping-pong).** `glFinish`
  guarantees the producer's render is complete before present, but it does
  NOT stop the producer from clearing the texture the sink is still reading
  cross-context. A single shared `out_tex_` therefore still races when two
  presents land close together: stepping while paused fires two presents
  ~1ms apart (the step's own present + the R2 repaint when the freshly-
  decoded exact frame lands), and the second composite's `glClear` wipes the
  texture the sink just received → both tracks flash black. `CompositorFbo`
  alternates between `out_tex_[2]` each `begin()`, so the texture being
  cleared is never the one most recently handed to the sink.

  **Amendment (superseded the "two buffers suffice" claim).** Two buffers only
  *lower the odds*: the sink and compositor run on unsynchronised threads, so a
  sink stalled behind a cache-miss decode during an aggressive scrub can be
  lapped and have its in-flight texture cleared before present. The real
  guarantee is now an explicit **held-texture handshake**: `begin(held_tex)`
  takes the texture the sink reports it is actively presenting (0 when idle) and
  skips both it and the just-published slot when choosing the next output slot,
  so the in-flight texture is never reused mid-draw. `kNumOutTex` is therefore
  bumped to **4** — enough that a free slot always exists after skipping those
  two — rather than a fixed 2-buffer ring being relied on for correctness.
  `glFinish` in `end()` still guarantees the producer's own render is
  GPU-complete before present. (The prior deferred NOTE — the global Effect
  Track output aliasing a single `effect_tex_[0]` — is now resolved: effects run
  through a 2-texture `effect_tex_[2]` ping-pong that never aliases its input,
  ADR-0046.)

## Open questions

- **Does the ScrubCache fill path also synthesise plans?** Today it produces
  per-clip proxies, not composited frames, so it never enters `composite()`.
  After this ADR, scrubbing-to-a-proxy still bypasses synthesis (proxies are
  already-rendered textures), but scrubbing-to-an-exact-frame should go
  through synthesise+execute like every other pull. Confirm this once we
  re-touch the scrub path.
- **Plan caching across frames.** When nothing changes between two grid
  times (paused, identical inputs), synthesis produces an identical plan.
  Caching by `(grid_t, timeline_version)` is straightforward but only worth
  it if synthesis cost shows up — defer.
- **Per-clip blend mode.** Currently only opacity ("over" blend). The IR has
  room for blend mode in `ClipRenderItem` when the feature lands.
