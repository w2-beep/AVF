---
status: accepted
amends: ADR-0009 (export lockstep pull — now video-only), ADR-0007 (Mixer pull tree)
---

# Audio export renders per-clip in parallel; acceptance is perceptual, not byte-identical

## Context

Export drove audio the same way Preview does: the lockstep loop pulled the
`Mixer` → `AudioTrack` → time-stretch tree block-by-block in timeline order
(ADR-0009). For a multi-clip, mixed-Speed timeline this serialises the single
heaviest cost in the whole export — the Signalsmith time-stretch over a large
volume of source audio (e.g. a 20s source consumed at 2× for a 10s clip), run
once, sequentially, on one thread. Measured: the audio worker monopolised
~11s while the video side finished in ~5.6s, so audio was the export long pole.

A parallel audio path raised a correctness question, because the natural
acceptance bar ("export audio is byte-identical to the old serial export", and
to Preview) turned out to be **unreachable on principle** — see the control
experiment below.

## Decision

Render export audio by **fanning each (track, clip) out to its own worker
thread**, then assembling the results, instead of one serial timeline walk. Equivalence rests on the fact that a clip's time-stretch state is
self-contained (primed on entry, flushed on exit), so a single-clip render
reproduces that clip's samples just as the serial multi-clip walk would enter
it. Per track the clips are stitched back together — back-to-back clips
concatenate their actual produced frames directly, a real gap inserts
timeline-derived silence — and tracks are summed in `track_id` order then
soft-limited, mirroring the serial `Mixer`.

**Acceptance is perceptual equivalence, not sample equality:** equal per-clip
timing, equal total length, and a matching per-100ms RMS energy envelope.

## Why byte-identity is not the bar

A control export rendered the timeline through the **serial** path twice and
compared the two runs:

- `serial vs serial` (identical code path, two runs): ~64万 differing samples,
  audible-magnitude diff from the first frame, `maxRelRMS ≈ 0.27`.
- `parallel vs serial`: more differing samples, but `maxRelRMS ≈ 0.23` — i.e.
  the parallel path's energy envelope is **at least as close to serial as
  serial is to itself**.

The hardware AAC decoder is not sample-reproducible across instances/seeks, and
the phase vocoder amplifies any 1-ULP input difference into a different (but
perceptually equal) phase reconstruction. So no serial-vs-parallel bar could be
met that the serial path doesn't already violate against itself. Sample-level
determinism would require a reproducible decoder (software decode, issue 0027).

## Consequences

- Export audio is ~2× faster (single-threaded ~11s → multi-threaded ~6s) and
  now overlaps the video fill instead of trailing it.
- The bottleneck becomes the single heaviest (track, clip) job; cutting a clip
  into sub-ranges for further parallelism (P2) is the next lever.
- Cancellation is coarser: `render_parallel` runs to completion before the audio
  worker re-checks `cancel_`, so a cancel issued mid-render is not honoured until
  the (multi-second) audio render finishes. Acceptable at current export sizes;
  cooperative cancel inside the per-job pull loop is deferred.
- Export audio is no longer lockstep or sample-deterministic (ADR-0009 now
  applies to the video side only); `CONTEXT.md`'s **Export** entry is split
  into a deterministic video side and a perceptually-equivalent audio side.
- The pure assembly logic (per-track stitch offsets, gap silence, cross-track
  sum order, total length) is extracted into a host-testable core value type
  (`AudioMixPlan`), keyed on `PlacedClipMap` + each clip's produced frame count;
  the platform layer only decodes/stretches into PCM and executes the plan.

## Considered options

- **Keep the serial lockstep pull.** Rejected: it serialises the export long
  pole for no determinism benefit the path can actually honour.
- **Parallelise but keep a byte-identity gate.** Rejected: unreachable, as the
  serial-vs-serial control shows; it would fail forever on decoder/vocoder
  non-determinism that is inaudible.
- **Software-decode first for determinism, then parallelise.** Deferred (issue
  0027): it is the right route to true reproducibility but yields no perceptual
  gain and is a larger change; the parallel win is independent of it.
