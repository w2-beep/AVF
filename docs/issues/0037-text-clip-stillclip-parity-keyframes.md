# 0037 — Text Clip parity: transform / opacity / effects / transition / keyframes

Type: AFK

## Parent

ADR-0036 (Text Clip composes with the existing clip machinery for free, as Freeze does).

## What to build

Verify and lock in that a Text Clip is an ordinary clip downstream of its Text
Pass: it honours the full Layout transform (scale/rotate/translate, ADR-0034),
opacity, Clip Effects, transitions, and Property Curve keyframes — the same way
Freeze does — with no text-specific branches in the compositor.

Mostly wiring + regression tests: route the Text Pass output texture through the
same `ClipRenderItem` path as a video frame and prove the shared machinery
applies. Keyframed transform/opacity fall out of the existing Property Curve
evaluation.

> **Correction (superseded by the ADR-0033 update).** This issue originally said
> a still clip's *constant* time-remap feeds curves a "stable source-time". That
> would FREEZE the animation — a constant source-time samples a constant curve
> value. Still clips (Text, Freeze) instead evaluate Property Curves in
> **clip-relative timeline-time** (`grid_t - timeline_start`), so a text/freeze
> clip's keyframes animate over its timeline span. See the ADR-0033 "Update"
> section. The acceptance below holds; only the mechanism description changed.

## Acceptance criteria

- [ ] A Text Clip with keyframed scale/translate/rotation + opacity animates via
      the existing Property Curve path (no new evaluation code).
- [ ] A Text Clip takes a Clip Effect (e.g. grayscale) and participates in a
      transition with a neighbouring clip.
- [ ] Preview = Export for an animated, transformed Text Clip.
- [ ] No text-specific branch added to `synthesise_plan` beyond producing the
      `TextSource`; the executor's existing layout/opacity/effect path is reused.
- [ ] Unit tests + scenario tests stay green.

## Blocked by

- 0034 (text spine).
