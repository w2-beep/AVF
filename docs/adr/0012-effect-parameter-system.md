---
status: proposed
---

# Effect parameters: open ParamValue + JNI dataclass instance

## Context

ADR-0010 introduced Effect Track + Clip Effect with explicit Scope; 0017
landed Effect Track plumbing using tracer-bullet param-less shaders
(`grayscale`, `invert`, `passthrough`). 0019 turns "effect" into the
Effect Definition (template) + Effect Instance (use) split recorded in
CONTEXT.md, parameterised by a typed value table. The shape we pick here
constrains 0020 (keyframes — time-varying values) and 0022 (generative
effects — texture inputs), so the trade-offs are recorded.

## Decision

- **`ParamValue` is an OPEN variant of `float / vec2 / vec3 / vec4 /
  color`.** Texture uniforms (sampler2D LUTs, sticker textures, noise
  maps) are deferred to 0022 — recorded as a planned variant slot but
  not implemented. This pulls texture lifecycle (GLuint ownership,
  upload timing, format negotiation, async-upload error paths) out of
  0019 entirely.

- **Effect arguments live ONLY on the descriptor.** No live setter API:
  `ClipDescriptor::effects` and `add_effect_span` carry full
  `EffectInstance` values; changing a parameter requires teardown +
  rebuild. Keyframes (0020) keep the descriptor as source of truth — a
  keyframe curve is static *data* evaluated per frame, not a runtime
  mutation. A live setter would require stable IDs for clips and
  effects (currently both are indexed by vector position), which is a
  separate decision worth deferring until a slider-driven UI need
  appears.

- **JNI uses a Kotlin `EffectInstance` data class with JNI FieldID
  cache.** Deliberately deviates from AVF's "primitives only over JNI"
  precedent (existing JNI surface uses only `jstring`, `jobjectArray`
  of strings, `jlong`, `jfloat`). The class has flat fields — `name`,
  `paramKeys`, `paramValues` — so JNI walks three primitive-typed
  Object fields per instance with no Java `Map` traversal. The class
  name matches CONTEXT's term (Effect Instance, not "Spec") so the
  vocabulary doesn't drift across the language boundary.

- **Existing tracer-bullet effects evolve into the new shape, not
  alongside it.** `grayscale` gains an `intensity: float` parameter
  defaulting to 1.0; `invert` and `passthrough` keep zero-param
  schemas. The catalogue is uniform: every Effect Definition has a
  (possibly empty) param schema, no special "param-less effect" code
  path. Existing demo callers (`effects = listOf("grayscale")`) stay
  visually identical because defaults reproduce the prior shader.

## Considered options

- **Texture as first-class `ParamValue` from day one** — rejected: pulls
  GLuint lifecycle, format/sRGB/NPOT negotiation, and async upload
  error paths into 0019. Keyframes (0020) would have to classify params
  as interpolatable vs step (textures are step-only) before that
  classification is needed. Wait for 0022 generative effects.

- **Live setter API (`set_effect_param`) in addition to descriptor** —
  rejected for now: introduces stable-id bookkeeping (clips currently
  indexed by vector position; deleting one invalidates every later
  index) without a concrete UI need. Re-evaluatable when a slider-
  driven param UI lands; the descriptor-only path stays usable
  alongside.

- **Parallel JNI arrays (`paramKeys: Array<Array<String>>`,
  `paramValues: Array<Array<FloatArray>>`)** — rejected: triple-nested
  arrays scale poorly when 0020 keyframes adds a fourth nesting level
  and 0022 adds a texture-handle channel.

- **JSON-encoded effect strings** — rejected: pulls in a JSON parser
  dependency we currently don't have, only to avoid ~30 lines of
  one-time JNI FieldID caching.

- **Keep current `vector<string>` shape and add params as a sibling
  `set_effect_param(clip_idx, effect_idx, name, value)` API** —
  rejected: same stable-id problem as the live setter, with the added
  cost of effect arguments living in two places (the descriptor's
  `effects` list and the parameter sidecar). Single source of truth
  is cleaner.

## Consequences

- Effect catalogue is uniform: every Effect Definition has a (possibly
  empty) param schema. `invert` and `passthrough` are zero-param
  definitions, not a separate code path.

- 0020 only needs to extend `ParamValue::value` from a `Constant` to a
  `variant<Constant, KeyframeCurve>` — the descriptor still owns the
  data, evaluation moves into the per-frame compositor pass.

- 0022 will add a `TextureRef` variant slot to `ParamValue`. At that
  point keyframes (0020) will have to classify params as
  interpolatable vs step (texture is step-only); deferring the
  classification keeps it out of 0019/0020.

- AVF's JNI style now allows "structured input via Kotlin data class +
  cached FieldIDs" as a sanctioned pattern (not just primitives).
  Future API expansions that face the same nested-array pressure
  should follow this precedent rather than reaching for parallel
  arrays.
