---
status: proposed
---

# VideoTrackSource — a random-access frame provider for scrubbing

## Context

Scrubbing (including backwards) and the future Compositor both need "give me the
frame at source-time T" — random access, not a push. Serving that by flush-seeking
the live preview graph on every drag-tick is too heavy: each tick pays an
`AMediaCodec_flush` + `start`, and it drags audio, the clock, and the audio sink
into a video-only interaction.

## Decision

Add a dedicated **VideoTrackSource** element (video-only) that owns its own demux +
decoder and exposes a **synchronous, by-time** retrieval:

```cpp
FlowReturn get_frame_at(ClockTime source_time, BufferPtr& out);
```

This is the same contract the Compositor and Export will use ("frame at time T"),
so playback, scrub, and export differ only in how T moves — monotonic, jumping, or
stepping. VideoTrackSource speaks **source-time**; the Clip/VideoTrack maps timeline-time →
source-time before calling.

The Compositor consumes VideoTrackSources via **direct `get_frame_at` calls** — a call
graph, not a pad pull. Pads and queues stay confined to the linear decode segments
and the Compositor → sink edge; random access lives only in the VideoTrackSource method.
(This refines ADR-0001, which floated the compositor pulling a VideoTrackSource by time.)

It caches decoded frames as **owned GL 2D textures**: each decoded frame is blitted
off the codec into a VideoTrackSource-owned texture and the codec output slot is released
immediately. The cache is a **GOP-aligned window** keyed by PTS — on a miss it seeks
to the keyframe and decodes the whole GOP into the pool (subject to a frame budget),
evicting the previous GOP. Intra-GOP scrub (either direction) is then a cache hit;
only crossing a GOP boundary costs a decode.

**Rollout is phased** (recommended; not yet ratified): VideoTrackSource first drives only
scrub while normal playback stays on the validated push/pull path (ADR-0001); the
Compositor + multi-track play/export come next; single-track playback migrates onto
VideoTrackSource last, retiring the special-case linear path.

> **Refined by ADR-0004.** The "single-track playback last" ordering above is
> pulled forward: to make seek land on the exact frame and then preview continue
> seamlessly from it, single-track preview moves onto `VideoTrackSource::get_frame_at`
> (streaming) now, ahead of the Compositor/multi-track work.

## Considered options

- **Reuse the live pipeline with coalesced flush-seek.** Rejected: a codec
  flush/restart per drag-tick, and it couples audio/clock/asink into every scrub.
- **Cache the codec's output frames directly (Surface slots).** Rejected: the
  Surface-mode output pool is ~8 deep; pinning frames to cache them starves the
  decoder (the same pressure behind the `q-v-render` deadlock).
- **CPU-frame cache (glReadPixels / ImageReader).** Rejected: readback is expensive
  and defeats GPU decode; only plausibly useful feeding an export encoder.
- **No decoded-frame cache.** Rejected: every scrub target re-seeks and re-decodes —
  exactly the latency we are removing.
- **Model random access as a pad getrange-by-time** (extend `PadGetRangeFn` with a
  position). Rejected: the VideoTrackSource → Compositor edge has no queue/decoupling to
  justify a pad, and it would burden the just-built pull API; `Pad::pull` keeps its
  no-arg sequential form.

## Consequences

- By-time retrieval needs a **position argument** beyond today's no-arg `Pad::pull`
  / `PadGetRangeFn`; the getrange path grows a target-time form.
- The owned-GL-texture GOP cache **decouples cache depth from the codec pool**, so a
  deep cache no longer threatens the ADR-0001 deadlock fix.
- **Backward scrub is cheap only within the cached GOP window**; far-backward across
  GOPs still re-decodes. VRAM is bounded by a frame budget (and optionally by caching
  at preview resolution) — both tunable, not architectural.
- `get_frame_at` **blocks** (it drives the codec Looper and waits). Callers run it on
  a timeline worker thread, never the UI thread. Interactive scrub coalesces
  **caller-side, single-flight**: a newer target overwrites the pending one; an
  in-flight decode is not preempted (a later, reversible optimization).
