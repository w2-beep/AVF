---
status: superseded by ADR-0013
---

# Interactive scrub has two precision tiers: keyframe-only while dragging, exact on settle

> **Superseded by [ADR-0013 — Interactive seek backed by a Scrub Cache of
> Proxy Frames](0013-interactive-seek-proxy-cache.md).** The two-tier precision
> story (a "fast" keyframe-only path vs an "exact" decoded path) turned out
> to bake codec-thrash into the design: the more responsive we tried to make
> the fast tier, the more it abused the same MediaCodec the exact tier needed.
> ADR-0013 sidesteps that by precomputing sparse Proxy Frames off the codec
> entirely, and the implementation is tracked by issues 0025 and 0026.

## Context

`VideoTrackSource::get_frame_at(T)` always lands on the **exact** frame: on a cache
miss it seeks to the keyframe `K ≤ T` and then decodes the whole `K..T` GOP
(ADR-0002). That is correct for a single deliberate seek, but it makes
*interactive* scrubbing (dragging the progress bar) expensive: every settle that
crosses a GOP costs a partial-GOP decode (tens to ~hundreds of ms on deep GOPs),
so the picture lags the finger. Today the Editor's `seek()` coalescing (latest
target wins, single-flight) hides this only by *dropping* intermediate targets —
the picture still doesn't track the drag, it just jumps to wherever you stop.

## Decision

Give scrub two precision tiers, chosen per request:

- **Keyframe-only (`Keyframe`)** — while the finger is moving: seek to the
  nearest keyframe `K ≤ T` and present it **without** decoding forward to `T`.
  One decode per keyframe; the picture "jumps" by GOP granularity but tracks the
  drag in real time.
- **Exact (`Exact`)** — on settle / finger-up: the existing `get_frame_at`
  behaviour, decoding `K..T` to snap to the precise frame.

The accuracy is a hint carried on the seek request; the UI sends `Keyframe`
during a drag gesture and `Exact` when it ends. This reuses the existing
coalescing + single-flight worker; it only adds a cheap path inside the
VideoTrackSource that stops after the keyframe instead of decoding to `T`.

This is **not** the same as frame-step (issue 0007): step moves the paused
cursor by exact decoded neighbours; scrub-precision-tiers is about the cost of
*absolute* seeks during a continuous drag.

## Considered options

- **Keep exact-only + coalesce (today).** Rejected as the eventual scrub UX:
  coalescing drops intermediate frames but never makes a single deep-GOP settle
  cheap, so a slow drag across GOPs still stutters and never tracks the finger.
- **Always keyframe-only.** Rejected: the user could never land on a precise
  frame, breaking frame-accurate trimming.

## Consequences

- The VideoTrackSource seek path gains a `Keyframe` early-out (stop after the seek's
  keyframe; skip the decode-to-`T` loop). Its cache window semantics must stay
  consistent so a following `Exact` seek to the same region is still a hit.
- The Editor `seek()` surface grows an accuracy argument (or a parallel
  `scrub_to`-style entry); how that reconciles with the collapsed
  `{prepare, play, pause, seek, step}` API of ADR-0004 is left to the issue.
- Scope: single-track preview only, consistent with ADR-0004. Deferred until the
  unified engine (issues 0001–0009) is green.
