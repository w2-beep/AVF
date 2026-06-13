# Scrub Cache + background proxy fill (dormant capability)

> Source: ADR-0013. Slice 1 of 2 (foundation; not yet on the render path).
> **Status: implemented** (this branch). Verification (count growing) is left to
> Slice 2's instrumentation.

## What to build

Stand up the **Scrub Cache** as a per-`VideoTrack` store of **Proxy Frames**
keyed by `(clip_index, source_pts)`, and fill it in the background without yet
wiring it into seek/render. Owned by `VideoTrack`, not `VideoTrackSource`,
because the track only keeps the active + prefetched source open at once
(sources churn as the playhead crosses clips); the track-level cache survives
that churn so far-clip pre-fill is even possible. After a clip is prepared, a
background worker samples preview frames across each clip's duration (default
~1 frame/second, O1 linear from the clip head) and lands them in the cache
as GL textures drawable by the Compositor.

The frames are produced by Android `MediaMetadataRetriever`
(`getScaledFrameAtTime` + `OPTION_PREVIOUS_SYNC`) on a Kotlin worker — its own
internal codec, so it never contends with the preview `MediaCodec`/demux. The
resulting `Bitmap` crosses JNI to a C++ fill thread that owns a **dedicated GL
context in the shared EGL group (F1)** and uploads each proxy to a `GL_TEXTURE_2D`.
Proxies are keyed by source-time and held under a lease so their lifetime is
independent of the preview decode path.

Resolution is a budget-driven knob (default full source resolution; downscale only
under memory pressure). This slice may hardcode a single resolution and a simple
upper bound on cached frames; the global cross-source eviction budget is out of
scope here.

This capability is **dormant**: nothing reads the cache yet, so seek/step/play
behaviour is unchanged. It is verified out-of-band (e.g. a debug count of cached
proxies growing after prepare).

## Acceptance criteria

- [x] After `prepare()`, a background worker fills the Scrub Cache for each video clip without blocking prepare or the preview path.
- [x] Fill uses `MediaMetadataRetriever` on a Kotlin thread; the C++ side uploads to a dedicated shared-group GL context (F1); the preview `get_mu`/context is never touched by fill.
- [x] Proxies are keyed by `(clip_index, source-time)`, held under a `TextureLease`, and are valid `GL_TEXTURE_2D` handles in the Compositor's share group.
- [x] Fill order is linear from the clip head (O1); the worker is single-threaded and walks every track's clips in order.
- [x] Seek, step, play, and export behaviour are byte-for-byte unchanged (cache is not consumed yet).
- [x] A debug path can report the number of proxies currently resident (`Editor::scrub_proxy_count()` / `NativeEditor.scrubProxyCount()`).
- [x] Android C++ target builds; host build unaffected.

## Implementation notes

- New C++ class `avf::android::ScrubCache` (`include/avf/platforms/android/scrub_cache.h`,
  `src/platforms/android/scrub_cache.cc`): owns a `GlHeadlessContext` in the shared EGL
  group (F1) + a dedicated upload thread; takes RGBA8888 frames via
  `enqueue_proxy(clip_index, src_pts_ns, …)`; serves
  `lookup_at_or_before(clip_index, src_pts_ns)` for Slice 2.
- `VideoTrack` owns the cache (started in `open()`, stopped in `close()`) and exposes
  `enqueue_scrub_proxy / scrub_sample / scrub_proxy_count`. `VideoTrackPump`,
  `Compositor`, and `Editor` forward through unchanged. Demo wiring lives in
  `EditorActivity` + `ScrubCacheFiller.kt` (a Kotlin `MediaMetadataRetriever` loop).
- Open-question follow-ups (still deferred): exact tolerance value, global memory
  budget across caches, disk persistence.

## Blocked by

- None — can start immediately.
