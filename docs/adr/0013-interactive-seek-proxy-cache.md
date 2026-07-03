---
status: proposed
---

# Interactive seek shows a per-clip proxy frame immediately and converges to the exact decoded frame

## Context

Paused interactive seek (dragging the progress bar) is heavy today. `Editor::seek(T)`
wakes the timeline worker, which calls `Compositor::seek(T)` (each pump clears its
ring and kicks an async decode on its own thread) and then **blocks** in
`wait_pumps_ready(300)` until the freshly decoded exact frame lands, before
`present_at(T)` draws it. The decode itself is the cost: `VideoTrackSource::get_frame_at`
does a demux seek to the keyframe `K ≤ T`, a MediaCodec flush, and a `K..T` GOP
decode — ~100-280ms typical on 1080p. During a fast drag the worker can only
process ~6 of these per second, so the picture freezes/flashes and lags the finger.
ADR-0006's keyframe-only tier only removes the `K..T` part; the MediaCodec flush
(~30-80ms) remains, so it is still an order of magnitude away from "tracks the
finger". See ADR-0011 for the decode-ahead/composition-rate model this builds on.

## Decision

Stop trying to make the full-resolution decode fast enough. Instead, keep a cheap
**proxy frame** ready to show instantly, and let the exact decode catch up
asynchronously. Three pieces, all required together:

- **Scrub Cache (per `VideoTrack`, keyed by `(clip_index, source_pts)`).** A
  temporally sparse set of preview frames sampled across **every clip on a
  track** (default ~1 frame/second), held as `GL_TEXTURE_2D` in the shared EGL
  context group so the Compositor can draw them directly. Owned by `VideoTrack`
  rather than `VideoTrackSource` because a track keeps only the active +
  prefetched source open at once (sources churn as the playhead crosses clips):
  a per-source cache would be destroyed every time the user scrubs to a far
  clip, which is exactly what background pre-fill exists to support. The
  track-level cache survives that churn so a far clip the user has not yet
  reached can already have its proxies resident. Memory-only for now (disk
  persistence deferred).
  - **Resolution is a budget-driven knob, not a fixed downscale.** The
    architecture is resolution-agnostic — a proxy is just a texture. Default to
    full source resolution (1080p) for short clips / when the memory budget
    allows, since a full-res proxy is pixel-identical to the exact frame at a grid
    point and removes the proxy→exact sharpness step entirely. Downscale (e.g.
    540p, ~1/4 the memory) only when a global texture-memory budget is under
    pressure (multi-clip / long timelines). Resolution affects *only* memory;
    it never affects the temporal-approximation artifact, which is a function of
    grid density alone.

- **Render-time fallback at the Compositor (P1).** `sample_composite(T)` first asks
  the pump for its decoded ring frame; if that frame is within a tolerance of `T`
  it is drawn (exact, full-res). Otherwise a new **non-blocking, read-only**
  `pump->scrub_sample(T)` reaches through to the **track's** Scrub Cache and
  returns the nearest proxy frame `≤ T` (mapping timeline-time to clip + source-
  time inside the track, so the Compositor stays oblivious to clip boundaries).
  The decode thread is never touched by this path, so proxy frames refresh at
  vsync (≈60Hz) even while a 1080p decode is in flight.

- **Event-driven re-present (R2).** The paused-seek path drops the blocking
  `wait_pumps_ready` and presents immediately (proxy-or-exact). The timeline worker
  also wakes on pump frame-ready, so when the exact decode lands (~150ms later) it
  re-presents and the picture upgrades from proxy to full-res in place. Finger
  still → final decode lands → converges to exact → idle (no spin).

**Proxies store the raw decoded source frame, not a post-effect image.** Both the
proxy and the exact frame flow through the same `sample_composite → composite` path,
where Clip Effects and Effect Track scopes are applied live. So a proxy automatically
gets the same effects as the exact frame (consistent picture), and changing an effect
parameter does **not** invalidate the Scrub Cache — only replacing the clip's source
does. Proxies are keyed by source-time, so trimming/moving the clip on the timeline
(which changes timeline-time, not source pixels) also leaves them valid.

**Fill order is linear from the clip head (O1), with a hook for later locality.**
The worker fills from `source_in` forward (fastest, since MMR keyframe seeks advance
in order; a ~1-minute clip fills in ~6-9s, and users typically watch the head first).
The worker's "next fill target" is an externally-updatable value defaulting to linear
advance; a future iteration can let the playhead/drag position drive it (O2:
fill-around-the-cursor) or do a coarse-then-dense two-pass (O3) without changing the
architecture. Not done in the first version because non-sequential MMR seeks are
slower and retargeting mid-drag adds complexity.

Consequences for the seek surface:

- **`seek()` becomes non-blocking and convergent** (immediate proxy, eventual
  exact). There is **no UI scrub/precise mode flag** — the same `seek()` self-adapts,
  honoring the "one seek, no modes" intent. The previously removed
  `SeekOptions`/`scrub_seek` machinery is **not** reintroduced.
- **`step()` stays blocking and exact** (it lands on a specific neighbour frame).
- **Export is unaffected** — it uses the deterministic lockstep pull (ADR-0009),
  not the interactive seek path.

The decode thread reuses the **non-preemptive latest-wins** behaviour: an in-flight
decode runs to completion; if a newer seek superseded it, the result is discarded
rather than interrupting the codec mid-flush.

> **Superseded by ADR-0014 (fill mechanism only).** The MMR-based fill described
> in the next two paragraphs has been replaced by a dedicated core-decoder fill
> source that generates proxies entirely on the GPU. The rest of this ADR (Scrub
> Cache structure, render-time fallback P1, event-driven re-present R2) stands.

The Scrub Cache is filled by a **background worker using Android
`MediaMetadataRetriever`** (`getScaledFrameAtTime` + `OPTION_PREVIOUS_SYNC`), run
in Kotlin/Java (no NDK API) with the resulting `Bitmap` handed across JNI and
uploaded to a shared-group GL texture. This is the first time Kotlin *feeds pixel
data into* the otherwise pure-C++ avf core; it is deliberate, to avoid standing up
a second demux+MediaCodec pipeline per source (codec-instance limits) or a software
decode path. `MediaMetadataRetriever` uses its own internal codec, so fill decode
does **not** contend with the preview `MediaCodec`/demux at all.

The fill path uses a **dedicated GL context in the shared EGL group (F1)**, not the
source's preview context. EGL contexts in one share group can each be current on a
different thread simultaneously, so proxy uploads never touch the preview context's
`get_mu`/`make_current` (which would be fragile context ping-pong) nor burden the
render thread. The Kotlin MMR thread only produces `Bitmap`s; a C++ fill thread that
owns the dedicated context performs the `glTexImage2D` upload, keeping EGL off the
JVM thread. Proxy textures are visible to the Compositor via the share group, the
same guarantee the preview `GlFrameCache` already relies on. The only state shared
with preview is the Scrub Cache structure (one mutex) and the global texture-memory
budget.

## Considered options

- **Push the proxy into the pump ring on seek (P2).** Reuses `sample()`'s
  nearest-`≤T` logic with minimal code, but the proxy push happens on the pump
  thread which is about to block ~150ms on the real decode — proxy refresh caps at
  ~6Hz during a fast drag, defeating the whole point. Rejected.
- **Standalone proxy provider beside the pump (P3).** Most decoupled, but requires
  a new frame-provider abstraction and its own cross-context GL management.
  Over-engineered for now; P1 reuses the existing shared-context path.
- **Free-run the worker at composition rate while scrubbing (R1).** Simpler than
  R2's pump→worker wakeup, but spins composite+draw every tick during the drag and
  its tail. Kept as a fallback only if the R2 wakeup plumbing proves troublesome.
- **Second demux + MediaCodec pipeline per source for fill.** Fastest fill
  (hardware), but doubles codec instances — the per-device H264/HEVC instance cap
  is a real ceiling we have already hit. Rejected.
- **Software (libavcodec) decode for fill.** Zero codec instances, fully isolated,
  but slow/hot on low-end devices and adds a second decode path to maintain.
  Rejected.
- **ADR-0006 keyframe-only tier alone.** Removes GOP decode but not the MediaCodec
  flush; still ~50-100ms/seek, an order of magnitude short of finger-tracking.
  Superseded by this proxy approach as the path to a smooth scrub.
- **Block-and-decode (today).** Correct but the picture freezes ~150-300ms per
  seek and cannot track a drag. Replaced for interactive seek.

## Consequences

- **Two residual artifacts, inherent to a sparse proxy cache, not bugs:**
  (1) at the default ~1s grid, stopping between grid points or a slow drag shows a
  proxy up to ~1s off in content until the exact frame lands (tighten the grid to
  reduce); (2) during the background fill's warm-up window (a freshly imported
  ~1-minute clip takes ~6-9s to fill), dragging into an unfilled region shows the
  nearest already-filled proxy until the exact decode corrects it.
- **A visible proxy→exact sharpness step** when the finger stops (~540p → 1080p,
  ~150ms after settle). Matches CapCut-class editors. Tunable via proxy resolution.
- New background worker + memory: ~500MB per filled minute at 1080p/1s (~120MB at
  540p). A global texture-memory budget with eviction is required before multi-clip
  / long timelines, and is what drives the resolution knob down under pressure.
- New JNI direction (Kotlin → C++ pixel upload) and a new shared-group GL upload
  path; the avf core gains a dependency on a platform-supplied frame producer for
  the Scrub Cache only.
- Tolerance for "exact enough" (proxy vs decoded at render time) is a new tuning
  knob; starting point ~200ms, to be validated.

## Amendment — `do_seek` keeps the last full-res frame through the decode window

The original flow (this ADR's Context, and the "P2 rejected" note) had each pump
**clear its ring up front** on seek, then kick the async decode. That opens a
window: for the tick(s) between the seek and `get_frame_at` landing on the worker
thread, `sample()` returns `got=0` (empty ring), so the render-time fallback (P1)
reaches for a Scrub-Cache **proxy** every single seek — even when the exact frame
is milliseconds away. On a slow back-and-forth scrub this is the constant
`exact→proxy→exact` flip (the "scrub goes soft, snaps sharp on stop"), and inside
a **transition** it is the user-visible flash: the live side draws a low-res proxy
(e.g. 405×720) against the full-res frozen snapshot (1080×1920) — a one-frame
resolution mismatch.

**Decision:** `do_seek` no longer clears the ring pre-emptively. It decodes first
and lets `push_frame()` swap the exact frame in once it lands (the same
decode-first discipline `do_warm` already uses). The previously committed full-res
frame stays resident, so during the decode window `sample()` returns the **nearest
sharp frame** instead of nothing. `set_playhead()`'s playhead-driven eviction
already retires frames that fell behind the moved playhead, so the ring does not
accumulate.

This does **not** abandon the proxy: the exact-tolerance in `preview_is_exact`
(~200ms) still gates it. A slow scrub keeps the held frame within tolerance → it
counts as exact → sharp, no flash. A **fast drag that outruns decode** leaves the
held frame >tolerance from `T` → it fails the exact test → the fallback still
serves the fresh proxy, so fast scrub stays finger-tracked rather than showing an
old sharp frame. The proxy window collapses to exactly the case it was meant for
(decode genuinely can't keep up), instead of firing on every seek.

**Present-time bounded wait (the primary fix).** The keep-ring change alone was
insufficient: on a *backward* scrub the held ring frame is hundreds of ms *ahead*
of the new target, so it fails the tolerance and the interactive present still
drew a proxy for the one tick before the exact landed (~2ms later, a GlFrameCache
hit). That single proxy tick, when it straddles a vsync, is the occasional
transition flash. So the interactive-seek present now takes the **same bounded
wait the committed seek uses, capped at ~one 60Hz frame (16ms)**:
`seek() → wait_pumps_ready(16) → present_at()`. `wait_pumps_ready` returns the
instant the frame is ready, so a cache-hit landing presents the exact frame
directly with no added latency and no proxy tick; a genuine cache miss times out
in ≤16ms and presents the proxy as before, then R2 converges — fast scrub into
undecoded territory stays responsive. The committed path keeps its 600ms cap
(it must wait out a full keyframe decode).

## Open questions (deferred, not yet decided)

- Exact tolerance value for the exact-vs-proxy render decision (starting point
  ~200ms).
- ~~Multi-clip handling within one track: each clip's source has its own Scrub
  Cache (per `VideoTrackSource`), so this is mostly continuity of the fill worker
  as the track's active clip changes — to be confirmed during implementation.~~
  **Resolved during Slice 1 (issue 0025) — the cache is owned by `VideoTrack`
  and keyed by `(clip_index, source_pts)`, so multi-clip "continuity" is just
  the fill worker walking the track's clips in order.**
- Global texture-memory budget + eviction policy across all sources' Scrub Caches
  and the preview `GlFrameCache` (this is what drives the resolution knob down).
  Per-source invalidation itself is decided above (source replacement only).
- Disk persistence of the Scrub Cache across sessions (web CapCut uses OPFS; the
  Android analogue would be `cacheDir` keyed by source path+mtime+size).
