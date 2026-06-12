---
status: proposed
---

# Effect Track: time-ranged effects with an explicit scope, over an explicit track order

## Context

Today "effect" means a GL filter attached to a single clip (`ClipDescriptor::effects`,
applied by the GL sink to that clip's picture). Editing needs a second, distinct
notion the user described as a "timeline effect": an effect that covers a span of
timeline-time and applies to *everything playing in that span*, not one clip —
e.g. "make 0–5 s black-and-white", "fade this region".

We grilled this against 剪映 (CapCut), the dominant reference, in two passes. The
first pass took the loose description "an effect track applies to all video tracks
below it" at face value and modelled scope as the effect's **z-position** (affects
everything beneath it). A closer second pass corrected this: 剪映's effect scope is
**not** positional. An effect carries an explicit **作用对象 (target/scope)** —
default the main track, switchable to **全局 (all tracks)** or **a specific track**
— and effect tracks live in a fixed high render band (render_index ~10000, above
all video), not interleaved between video tracks. The "applies to tracks below"
phrasing was an approximation of the 全局 default behaviour, not the mechanism.

Our 0013 Compositor composites tracks bottom-up into one FBO accumulator; after the
last track the accumulator holds the whole composite — exactly the input a global
(全局) timeline effect needs.

## Decision

Introduce **Effect Track** as a first-class kind of track distinct from the
existing **Clip Effect**, carrying time-ranged effects with an **explicit scope**.

- **Model (剪映 explicit scope, not z-position).** An Effect Track carries
  time-ranged effects instead of a source. Each effect span declares a **scope**:
  `global` (the whole composited frame) or `track:<id>` (one specific track's
  picture). Scope is explicit, **not** derived from where the effect track sits in
  the stack. Outside its time ranges the effect is a pass-through (as if absent).
  - `global` → the effect runs on the final composite (after all tracks are
    composited).
  - `track:<id>` → the effect runs on that one track's frame before it is
    composited (a per-track effect).

- **MVP scope: `global` only.** This round implements `scope = global` (the
  user's original "make this span of the whole picture B&W" case). The data model
  carries the `scope` field from day one, so adding `track:<id>` later is a new
  value on an existing axis, not a rewrite. `track:<id>` targeting is a later
  issue (and overlaps with per-track effect, the 13f concept).

- **MVP nature: adjustment-only.** Effects that take the composite as input and
  re-render it (grayscale / blur / colour). Generative/overlay effects (剪映's
  流星雨/光斑 that *add* content independent of what's below) are out of scope —
  those are closer to a procedural source clip and can come later.

- **Explicit track stack is the z-order source of truth.** `add_track(id, kind)`
  becomes the backbone: declaration order = z-order (bottom→top), and `kind ∈
  {video, audio, effect}`. Clips reference an already-declared media track;
  effect spans are added to an effect track. This replaces today's *implicit*
  z-order (first-seen `track_id` in the flat clip list), which cannot express
  "an effect track interleaved between two video tracks". For back-compat,
  `add_clip` to an undeclared `track_id` auto-appends a video track at the top
  of the stack (preserving the 0013/0014 demo flow); effect tracks, having no
  clips to infer from, must be declared explicitly.

- **Effect Track is video-only; audio effects are per-clip.** We initially
  assumed an audio Effect Track degenerating to "the whole mix", but 剪映 does
  not work that way: its audio effects (变声/混响/EQ/淡入淡出) are all
  **clip-attached**, it has **no** audio effect-track-over-the-mix, and "global"
  audio is just per-track volume balancing done by hand. So the audio analogue
  of a timeline effect is a **per-clip audio effect** (the audio twin of Clip
  Effect: voice-change, reverb, EQ, fade-in/out on a clip), modelled separately
  in a later issue. Effect Track stays a purely **video** concept (it needs the
  z-order stack, which audio's summing Mixer does not have). A master / whole-mix
  audio effect (e.g. timeline-wide fade-out) is a possible future addition but is
  not 剪映's model and is out of scope here.

- **Parameters / keyframes are a separate, orthogonal layer.** The Effect Track
  *plumbing* (z-stack participant, re-process accumulator, time ranges) is built
  to its final shape this round, but effects reuse the existing param-less
  shaders (grayscale/invert/passthrough) as a tracer bullet. A parameter system
  on the effect *definition* (`GLEffect{name, shader, params}`, shared by Clip
  Effect and Effect Track) and then time-varying keyframes are later issues;
  adding them does not throw away the plumbing.

## Considered options

- **Scope by z-position ("affects everything below my place in the stack").**
  This was the first-pass decision; rejected after closer research. It is not how
  剪映 works (剪映 uses an explicit 作用对象), it cannot target a single upper
  track, and "everything below" diverges from 剪映's "one specific track" once
  three or more tracks exist. The explicit-scope model is more faithful and the
  `global` case still reuses the 0013 FBO accumulator.
- **Keep implicit first-seen z-order; express effects as source-less "effect
  clips" in the flat clip list.** Rejected as intermediate-state code: it
  overloads `ClipDescriptor` (source becomes optional) and cannot reliably name
  tracks for `track:<id>` scope.
- **Fold Transition into Effect Track.** Rejected: a Transition blends **two**
  clips' frames over their **overlap** region (the one sanctioned exception to
  the same-track non-overlap rule); an Effect Track re-processes **one** input
  over an arbitrary range. Different inputs, different mechanism. Transition stays
  deferred (ADR-0008) and will be modelled separately.

## Consequences

- The vestigial `add_track`/`remove_track` (currently populated but never
  consumed) become load-bearing: the declared track list drives z-order (for
  video compositing) and provides the track ids that an effect's `track:<id>`
  scope can name.
- For MVP (`global` scope), the Compositor runs the effect pass on the final FBO
  accumulator over the effect's time spans; `track:<id>` later runs the pass on
  one track's frame pre-composite.
- Effect Tracks need no decoder and no bounded-activation budget (no source), so
  they don't compete for the ~2-decoders-per-track limit (ADR-0008).
- "Effect" alone is now ambiguous in the codebase and the glossary forbids it:
  say **Clip Effect** or **Effect Track**.
