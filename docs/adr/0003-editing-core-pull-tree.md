---
status: proposed
---

# The editing render core is a by-time synchronous pull tree

## Context

Scrubbing, multi-track preview, and export all reduce to the same question:
"give me the composited frame at time T." They differ only in how T moves.

## Decision

Every node in the editing render graph exposes `get_frame_at(time)` and returns one
frame **synchronously**. Leaves are **VideoTrackSources** (source-time, ADR-0002); the
interior **Compositor** maps timeline-time → source-time for each active track, fans
out to its VideoTrackSources, and blends in z-order into one output frame.

Consumers pull the **root** by time and own the **pacing**:

- **scrub** — a worker thread pulls single frames at jumping T;
- **preview** — T advances at frame rate, paced off the clock;
- **export** — a deterministic loop steps T per output frame, as fast as it can.

This call tree is **distinct from** the linear push/pull pad pipeline (ADR-0001),
which still drives the decode side inside each VideoTrackSource and the simple
single-clip preview. Pads/queues carry the linear streaming data; the call tree
carries time-aligned random access.

## Considered options

- **Self-clocked pushing Compositor** (its own thread, pushes frames on a clock).
  Rejected: scrub needs one frame at a chosen T and export needs deterministic
  stepping — a free-running pusher serves neither, forcing three mechanisms where
  one pull-by-time suffices.
- **Push-aggregator compositor** (GStreamer-style). Already rejected in ADR-0001 for
  the editing core: it does not serve frame-level random access.

## Consequences

- **Pacing is the consumer's concern, never the graph's** — there is no clock inside
  the tree. The same Compositor serves real-time preview and lockstep export.
- A blocking `get_frame_at` at the root **cascades down** the tree: one slow
  VideoTrackSource stalls the whole composite. Acceptable because each leaf is GOP-cached
  (ADR-0002) and the root is pulled on a worker thread, never the UI thread.
- Audio has no place in this video call tree; the audio **Mixer** and the master
  clock are a separate concern, not yet designed.
