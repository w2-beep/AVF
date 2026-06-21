# Transition shader substrate: two-sampler gl-transitions programs + name-keyed catalogue

Status: proposed (design only — not yet implemented)

## Context

ADR-0029 fixed the Transition *timing* model (no-ripple window `[T0-D/2, T0+D/2]`,
frozen-frame fill, audio hard-cut, progress `p` computed in `core/render_plan_synth`,
synthesis kind-agnostic, no-stall prewarm of the frozen boundary frames). For the
*executor* it shipped a per-kind C++ `switch` in `compositor.cc` (dissolve = weighted
blend, fade-through-black = weighted blend, the four wipes = `glScissor`) plus a closed
`TransitionKind` enum whose integer values are a JNI/demo ordinal contract. Its premise
was "adding a kind = one new branch in the executor".

We now want a transition **library** that keeps growing (slide/push first, then more).
The status quo fights that on three fronts:

1. Every new transition touches executor C++ **and** the enum **and** the JNI ordinal
   **and** the Kotlin picker — four edits for one effect.
2. Slide/Push cannot be expressed as a weighted blend or a scissor rectangle: they
   need the two pictures kept as *separate* textures and combined by a spatial uv
   offset. The current "two weighted blits into one shared target" merges them too
   early to slide independently.
3. The per-kind pixel formula lives as branchy C++ in the one layer with **no host-test
   coverage** (`scenarios.md`: "the executor stays a thin GL adapter… this project's
   two worst bugs lived here").

Meanwhile the Effect Definition/Instance system (ADR-0012/0019) already provides exactly
the machinery a transition needs: a name-keyed catalogue of `{name, shader, param
schema}`, lazy program compile + cache (`get_effect_prog`), and `ParamValue` /
`gl_set_uniform` binding with default fallback. **A transition is essentially a
two-input effect.**

## Decision

- **Transitions render through ONE two-sampler shader, not a per-kind C++ branch.**
  A dedicated transition program samples `u_from` (the outgoing picture) and `u_to`
  (the incoming picture) over a full-canvas quad, parameterised by `u_progress` (the
  core's scalar `p`) and the definition's params. The executor's whole job becomes:
  render each side to its own full-canvas texture, then issue ONE transition draw. The
  ADR-0029 per-kind `switch` (dissolve/fade weights, wipe scissor) and
  `transition_blit_wiped` are **deleted**.

- **Adopt the gl-transitions contract verbatim.** Each transition is a GLSL snippet
  defining `vec4 transition(vec2 uv)` with helpers `getFromColor(uv)` /
  `getToColor(uv)`, `uniform float progress`, `float ratio`, plus typed uniform params
  carrying default annotations. A fixed wrapper supplies the helpers (sampling
  `u_from` / `u_to`). The published gl-transitions catalogue drops in essentially
  unmodified — carry each shader's upstream licence header when vendoring.

- **Transitions become a name-keyed catalogue mirroring effects.** Introduce
  **Transition Definition** `{name, shader, param schema}` and **Transition Instance**
  `{name, param values}`, reusing the Effect Definition/Instance machinery (program
  cache, `ParamValue`, `gl_set_uniform`). The closed `TransitionKind` enum and its JNI
  ordinal contract are **retired**: `add_transition` takes a transition name + a
  Transition Instance, exactly like an effect. The demo picker lists registered names.

- **Each side is pre-rendered to its own full-canvas texture (effects + aspect-fit
  baked in), then combined.** Slide/Push require the two pictures to stay separate up
  to the transition draw, so ADR-0029's "two weighted blits into one shared target" is
  replaced by "render A → `texA`, render B → `texB`, `transition(texA, texB, p)`".
  Off-canvas uv (slide/push) returns transparent, so the other side / lower tracks show
  through; the transition result still composites onto the canvas as one picture as
  today.

- **Migration is a hard cut, staged.** Port the existing six behaviours to
  gl-transitions GLSL one at a time, parity-checked on-device against the current
  output (dissolve → fade → the four wipes), **delete** the old switch/scissor path only
  once all match, then add slide/push as net-new definitions. No dual path — forking
  preview-vs-export or old-vs-new is how parity rots (`scenarios.md`).

### Explicitly NOT relitigated (kept from ADR-0029)

The timing model is unchanged: no-ripple, the straddling window, frozen-frame fill, the
audio hard-cut, `p` computed in `core/render_plan_synth`, kind-agnostic synthesis, and
the no-stall prewarm of frozen boundary frames into Compositor-owned textures. ADR-0030
only changes (a) **how** the executor turns `(from, to, p, name+params)` into pixels and
(b) **how** a transition is identified and authored.

## Considered alternatives

- **Keep the per-kind C++ switch + closed enum (status quo, ADR-0029).** Rejected for a
  growing library: four edits per transition, and slide/push can't be a weighted blend
  or scissor anyway.

- **Minimal viewport-offset for slide/push, reusing the existing two-blit path.**
  Cheapest diff and zero risk to the verified kinds, but adds a THIRD drawing mode
  (translate) on top of blend + scissor, does not generalise, and forfeits the
  gl-transitions catalogue. This would have been the right call for "just a handful of
  basics" — rejected only because the roadmap is explicitly a growing library.

- **Custom two-sampler convention (our own uniform/param names).** More control, but
  forfeits the free catalogue — contradicts the library intent.

- **Hybrid: keep the closed enum but back it with name-keyed definitions.** Rejected:
  two identity systems to keep in sync for no benefit once the picker just lists
  registered names.

## Consequences

- The executor gets **thinner**: no per-kind branch; the kind is data (a name + params).
  Adding a transition is pure data — register a definition — with zero C++ / JNI / enum
  churn.

- **New GL cost:** two canvas-sized intermediate textures (`from` / `to`) and one extra
  full-canvas pass, but only inside the bounded transition window (negligible against
  steady state; outside a window the single-clip fast path is unchanged). Memory ≈ +2
  RGBA canvas textures.

- **New texture-lifetime surface lands in exactly the layer that produced this
  project's two worst bugs** (frozen-frame lifetime; the observed export-teardown
  `GlFrameCache` leak). The `from`/`to` intermediates MUST be owned by `CompositorFbo`,
  allocated lazily, and torn down with the FBO — and re-verified, since the executor has
  no host coverage.

- **Host-testable parts unchanged / extended:** progress `p`, name→definition
  resolution, prewarm targets, and timeline validation stay in core with tests; only the
  GLSL pixel math is eye-verified (as today). The sweep (`test_scenario_matrix`) keeps
  asserting the anti-ripple property regardless of substrate.

- **API / demo churn:** `TransitionKind` enum + its JNI ordinal contract are removed;
  `add_transition` changes to a name + Transition Instance; the Kotlin `transitionKinds`
  ordinal list is replaced by registered names. The just-shipped transition demo is
  updated accordingly.

- **Easing is orthogonal and deferred.** `p` is linear in core today; an easing remap
  (ease-in-out, cubic, …) can later wrap `p` before the shader and apply uniformly to
  every definition. Out of scope here.

- **CONTEXT.md** gains Transition Definition + Transition Instance (mirroring Effect
  Definition/Instance); the Transition entry's "rule" is renamed to Transition
  Definition.
