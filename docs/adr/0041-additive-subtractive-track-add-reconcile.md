---
status: accepted
amends: ADR-0002 (Timeline Reconcile listed "a track added / removed" as a Rebuild-only fallback; this absorbs whole-lane add/remove in place)
---

# Timeline Reconcile absorbs whole-track (lane) add / remove in place

## Context

ADR-0002 introduced the Timeline Reconcile: re-parameterise the running pumps by
Clip Identity instead of tearing the graph down, so trim / move / Speed / gain /
opacity / Layout edits keep every decoder and the picture never flashes. Its
first cut only reconciled WITHIN a fixed track set — adding or removing a whole
track (lane) fell back to a full Rebuild (cold teardown + reopen every decoder),
which flashes the on-screen clip and re-opens avformat for audio.

But the 剪映-style editor mints and drops lanes constantly: dragging a text clip
onto a new lane, adding a 画中画 overlay lane, or emptying a lane by moving its
last clip away. Rebuilding on every lane change defeats the whole point of the
Reconcile for exactly the gestures users do most.

The insight: a track that appears only in the DESIRED set is **all-opens** (a new
pump), and a track that appears only in the CURRENT set is **all-closes** (an
emptied pump). Neither touches the decoders of any *kept* lane, so both can be
absorbed by the same per-track reconcile machinery already used for clip-level
add/remove — no global rebuild needed.

## Decision

**The Timeline Reconcile absorbs whole-lane add/remove in place. Buckets clips by
normalised track id; a lane present only in `desired` is built+started as a new
pump, a lane present only in `current` is stopped+dropped, and only a KEPT lane
(present in both) must still be purely additive OR purely reparam/delete. A kept
lane that both opens and closes a source in one edit still degrades to Rebuild.**

- The eligibility gate is pure, host-testable core: `compute_reconcile_plan` +
  `reconcile_plan_keeps_all_current` / `reconcile_plan_is_reparam_or_delete`
  (`core/reconcile_plan`), run per kept lane over its bucketed `ReconcileClipId`
  list. `Editor::Impl::inplace_eligible` (video) and the Compositor/Mixer
  `reconcile()` Pass-1 validation apply the same predicate — the platform layer
  decides nothing the core hasn't already ruled on.
- Video (Compositor + VideoTrack) and audio (Mixer + AudioTrack) reconcile by
  Clip Identity in lock-step, so an added lane opens decoders lazily (on first
  play) and a removed lane closes only its own source; kept lanes — notably the
  on-screen / audible one — keep every decoder. No avformat re-open, no audible
  gap, no black flash.
- Applied on the one timeline worker that owns the pumps, at a single committed
  point per edit (discrete action or gesture release), never concurrently with
  sampling.

## Considered options

- **Rebuild on any track-set change (ADR-0002 original).** Simple, but flashes
  and re-opens every decoder on the most common gestures (add lane, drop empty
  lane). Rejected.
- **A bespoke "track diff" path separate from the clip-level reconcile.** Two
  code paths that must agree on identity semantics. Rejected in favour of reusing
  `compute_reconcile_plan` per bucketed lane — one predicate, host-tested.
- **Keep emptied lanes around (never drop).** Avoids the all-closes case but
  leaks pumps and drifts the running track set from the project. Rejected.

## Consequences

- `CONTEXT.md` "Timeline Reconcile" no longer lists "a track added / removed" as
  a Rebuild fallback; the fallback shrinks to: delete the on-screen clip, source
  replace (Reverse toggle), or a single kept lane that both opens AND closes a
  source at once.
- Empty-lane collapse: dropping a clip onto a fresh lane when it is the sole
  occupant of its current lane would mint-then-drop back to one lane in the same
  spot (reads as "snap back"); the host degrades that to a plain in-lane time
  move (see `StudioViewModel.onMoveClipToTrack`).
- Overlay/text lane families (ADR-0006) never mix: a text clip mints only Text
  lanes, media only Overlay lanes; the cap is enforced host-side before the
  reconcile sees a new lane.
- Earlier code/comments mis-cited this behaviour as "ADR-0005"; ADR-0005 is the
  A/V split-per-clip-demux decision and is unrelated. Citations were corrected to
  this ADR.
