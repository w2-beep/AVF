---
status: accepted
supersedes: none
amends: ADR-0013 (Scrub Cache fill mechanism only)
---

# Scrub Cache proxies are filled by the core decoder on a dedicated source, generated entirely on the GPU

## Context

ADR-0013 fills the Scrub Cache with Android `MediaMetadataRetriever` (MMR): a
Kotlin thread decodes frames, hands `Bitmap`s across JNI, and a C++ thread uploads
them (`glTexImage2D`) into shared-group textures. Two costs of that path dominate
the experience:

1. **MMR re-seeks and re-decodes per frame.** Each `getFrameAtTime(OPTION_CLOSEST)`
   seeks to the prior keyframe and decodes forward to the target; consecutive calls
   do **not** share decode progress, so neighbouring samples in one GOP redundantly
   re-decode overlapping frames. A 10s/30fps/1s-GOP clip costs ~1275 frame-decodes
   + ~85 seeks for ~85 proxies. The fill is therefore slow, and since smooth scrub
   rides the proxy cache (measured ~5:1 proxy-vs-exact presents during a drag), a
   slow fill **is** the cold-start stutter the user feels for the first few passes.
2. **A CPU round-trip** (decode → `Bitmap` → RGBA → JNI → upload) for frames the
   GPU just produced, plus orientation/colour hazards (`getPixels` + manual vertical
   flip to undo RGB565/stride/origin mismatches).

ADR-0013 considered "a second demux + MediaCodec pipeline per source for fill" and
**rejected** it over the per-device H264/HEVC instance cap.

## Decision

Reverse that one rejection. Fill the Scrub Cache with the **core C++ decode
pipeline** instead of MMR:

- A **dedicated fill `VideoTrackSource`** (its own demux + MediaCodec, independent
  of the interactive preview source so it never contends with the scrub decode)
  sweeps each clip **linearly forward** via `advance_next` — continuous decode, **no
  per-frame seek**, each frame decoded exactly once (~300 decodes vs MMR's ~1275 for
  the 10s example).
- **Proxies are generated entirely on the GPU.** Each decoded frame is FBO
  downscale-blitted (reusing the source's OES→2D blit with the SurfaceTexture
  transform, so orientation/colour are correct by construction) into a small
  `GL_TEXTURE_2D`, and that texture's lease is registered directly into the
  `ScrubCache`. **No GPU→CPU readback, no CPU→GPU upload, no JNI pixel feed.**
- Fill stays **linear forward only** for now (playhead-first / fill-around-cursor
  remains the deferred O2 hook from ADR-0013), because `advance_next` is forward and
  seekless; chasing the playhead backward would reintroduce the per-frame seeks we
  are removing.
- Sampling grid (~100ms) and proxy resolution (long edge ~960px) are retained as
  budget knobs.

The Kotlin `ScrubCacheFiller` (MMR) and the JNI `enqueue_proxy(rgba)` CPU path are
retired.

## Mitigating the codec-instance cap (why the 0013 rejection no longer holds)

- The fill source is **transient and singular**: at most **one** fill decoder runs
  at a time, and it is **released as soon as the sweep completes**, so the steady
  state adds **zero** codec instances. The peak is +1 during fill.
- Streaming decode is ~4× less decode work than MMR's per-frame keyframe re-decode,
  so the +1 window is short.
- If the cap is still hit on a constrained device, the fill source open can fail
  gracefully and fall back to capture-on-decode (proxies for visited regions only);
  scrub still works, just with a longer cold window.

## Consequences

- Cold-start window shrinks substantially (faster fill) and proxies are
  sharper/correct-by-construction; the CPU↔GPU round-trip and the Kotlin→C++ pixel
  bridge are gone.
- `ScrubCache` gains a **register-by-GL-texture** API and must own the lifetime of
  textures minted on the fill source's context (shared EGL group). Deletion stays on
  the cache's own context via the existing lease/retire path.
- Peak +1 MediaCodec instance during fill (see mitigation); steady-state unchanged.
- The avf core no longer depends on a platform-supplied pixel producer for the Scrub
  Cache — fill is now pure core C++ + GL.
