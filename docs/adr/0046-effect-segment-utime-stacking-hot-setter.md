---
status: accepted
---

# Effect Segment: stable id + hot param setter, injected `u_time`, and global stacking

## Context

ADR-0010 introduced the Effect Track (time-ranged effects with an explicit
Scope) and ADR-0012 introduced the Effect Definition/Instance param model with
two deliberate deferrals: **texture params** (→ 0022) and a **live param
setter** (deferred "until a slider-driven UI need appears"). Wiring the 剪映
特效 page (an independent, draggable 特效 segment with a 强度 slider, a mix of
static and animated effects, stackable) makes all three of those needs concrete
at once. The engine changes are small; recording them keeps the deviations from
ADR-0012 legible.

## Decision

Three engine-side decisions, all serving the Effect Segment (CONTEXT term):

1. **Injected `u_time` for time-driven effects.** The executor binds a
   per-frame `u_time` uniform (span-relative seconds, `grid_t − span.start`) to
   any effect pass that declares it — the exact analogue of a Transition's
   engine-computed `u_progress`. Time-driven effects (`strobe`, `shake`,
   `pulse`) animate from this alone; they need no keyframes. `u_time` is NOT a
   user param and never appears in an Effect Instance's arg table. Because it is
   derived from the Composition Rate grid time, Preview and Export stay
   frame-identical.

2. **Global Effect Segments stack.** `RenderPlanPick::global_fx_span` (a single
   int, first-match-wins) becomes `global_fx_spans` (a vector): the synth
   collects EVERY active `global`-scope span at `grid_t`, in span declaration
   order, and the executor applies them as a chained full-frame ping-pong (it
   already loops over `plan.global_fx`). Stacking order = declaration order
   (later-added on top). This matches 剪映, where several 特效 coexist and
   compose.

3. **Stable Effect Segment id + hot param setter, amending ADR-0012.** Each
   Effect Segment carries a host-assigned stable id (the Clip Identity pattern).
   `Editor::set_effect_span_param(id, key, ParamValue)` finds the live span and
   mutates its Instance's arg in place; the next synthesised FramePlan reads it,
   so the change lands on the next frame with NO teardown/rebuild — the ADR-0003
   `setClipTransform` hot-path, now the sanctioned answer to ADR-0012's deferred
   "slider-driven UI need". A slider drives it live (no undo) and folds one undo
   on release (host side), per `latency-and-hot-update`. Args remain
   descriptor-owned (a Rebuild still reproduces the segment from its descriptor);
   the setter is a hot fast-path over that truth, not a second source of it.

Out of scope this round (unchanged): `track:<id>` scope (still `global` only,
ADR-0010), texture params (→ 0022), and generative/overlay effects (→ 0022).

## Consequences

- Effect Instance args now have two write paths: the descriptor (cold, Rebuild)
  and `set_effect_span_param` (hot, live). The descriptor stays the source of
  truth; the hot setter must target the same stored Instance so a later Rebuild
  is consistent.
- Effect Segments need stable ids in the engine's span list (previously indexed
  by vector position). `add_effect_span` gains an id; the reconcile diffs spans
  by id like clips.
- Stacking N global effects costs N chained full-frame passes at that frame —
  acceptable for the small N a user stacks; not budgeted like decoders.
- ADR-0012's "no live setter" bullet is superseded for effect params by decision
  3; its texture-param deferral stands.
