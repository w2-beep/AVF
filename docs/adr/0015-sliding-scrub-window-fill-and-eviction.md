---
status: accepted
amends: ADR-0013 (eviction policy and fill order), ADR-0014 (fill source lifecycle)
---

# Sliding Scrub Window drives Scrub Cache fill density and eviction

## Context

ADR-0014 fills each track's Scrub Cache with a transient `VideoTrackSource` that
sweeps the whole clip linearly forward at a single 100ms grid, then closes. That
works for 10-30s clips (~1s cold-start, ~100 proxies/track) but breaks down on
longer content and on mid-session re-targeting:

- **Whole-clip 100ms fill is wasteful** on long content: a 30 minute clip is
  18000 proxies (~36GB at 540×960). The current 512-frame FIFO cap bounds memory
  but evicts the wrong things (oldest insertion, not "farthest from where the
  user is looking").
- **Once the sweep finishes, the cache is static.** Mid-session changes (user
  seeks to a far region; or, when a UI eventually exposes timeline zoom, wants
  denser proxies inside a narrow region) have no way to re-target fill.
- **A single density is one choice too many.** A user dragging in a ~10s region
  wants ~100ms grid; a user big-jumping to anywhere wants *some* proxy within
  ~1s of any point (`hold-last-frame` waits 500ms+ for the exact decode, visibly
  stale on big jumps).

ADR-0013 explicitly left two hooks for this: **O2 fill-around-cursor** and
**O3 coarse-then-dense two-pass**. This ADR cashes both in, as a single
mechanism.

## Decision

Drive Scrub Cache fill by a **Scrub Window** (see CONTEXT.md): a `(center,
dense_span, dense_interval, coarse_interval)` tuple. The Compositor owns the
timeline-time tuple, fans it out to each `VideoTrack` (which maps it to per-clip
source-time), and `ScrubCache` uses it as both fill density rule *and* eviction
metric. The fill worker becomes one continuous, density-adaptive forward decode
instead of a one-shot whole-clip sweep.

### State-update split: state always tracks, fill activity is paused-only

Window **state** is updated on every `Editor::seek` and on a throttled playback
tick (so paused-then-scrub finds a relevant cache no matter when the user
pauses). Fill **activity** is gated by the paused-state:

- **Playing**: fill source closed, **+0** codec instances (preserves ADR-0014's
  zero-steady-state promise).
- **Paused**: fill source alive on the clip the window center is in; window
  changes become demux seeks, not codec re-inits.

Catch-up on `play→pause` is bounded by ~500ms for default geometry on the test
content, well within the human "press pause → reach for progress bar" latency.

### Density: one forward stream with adaptive grid (subsumes ADR-0013 O3)

`fill_loop` is a single `advance_next` stream over the window's clip. Per
decoded frame:

```
distance = |frame_pts - center|
grid     = (distance < dense_span / 2) ? dense_interval : coarse_interval
if frame_pts is on grid AND not already cached:
    enqueue_proxy_texture(...)
```

Defaults: `dense_span = ±10s` at `dense_interval = 100ms` (~200 dense grid
points around center), `coarse_interval = 1s` over the rest of the clip.
Proxy `max_dim = 960` (unchanged from ADR-0014).

This is **O3 done as a single-pass density rule**, not two distinct passes —
same effect, no phase boundaries, no cancellation/restart edge cases. Crucially,
ADR-0014's "no per-frame seek" property is preserved: density is decided at
registration time, not at decode time.

The fill stream demux-seeks only on **non-contiguous window movement**: the
user seeks backward of the fill cursor, or forward by more than `2 × span`.
Every other window movement is absorbed by continuing the existing stream.

### Eviction: per-track byte budget, distance-from-center metric

`ScrubCache` is given the clip layout (`set_clip_layout(timeline_starts,
source_ins)`) once and the current `set_eviction_center` on every center
update. When `resident_bytes > byte_budget`, entries with the largest
`|timeline_pts - center|` are retired first; insert order is the tiebreaker.

This cleanly fits the two-density model:

- Dense entries are within `±dense_span/2` of center by construction → bounded
  max distance.
- Coarse entries can be arbitrarily far.
- ⇒ Far coarse entries **always** evict before any dense entry, so the dense
  window is structurally protected from any reasonable budget pressure.

Default `byte_budget = 512MB / track`, override via
`Compositor::set_scrub_byte_budget`. The default is sized so the dense window
(±10s × 100ms × ~2MB ≈ 400MB) fits with ~100MB of headroom for coarse —
big enough that short clips never trigger eviction (matching ADR-0014
behaviour), small enough that long clips evict only the truly distant coarse
entries.

### Fill source lifecycle: B-strict — one alive per track during paused state

The fill `VideoTrackSource` is opened on `pause()` (or on `VideoTrack::open` if
the track starts paused) and closed on `play()`. Cross-clip window movement
closes the old fill source (after `flush()`, so no in-flight downscale samples
a deleted texture) and opens a new one on the new clip. At most **one** fill
MediaCodec per track at any moment, regardless of clip count.

This refines ADR-0014's "transient and singular" promise from
*sweep-bounded* to *paused-state-bounded*. Steady-state during playback is
unchanged (still 0). The peak is still `+1 / track`.

### API and CPU path retirement

The new public surface is three setters on `Compositor`, fanned out
identically to `VideoTrack`, fanned out as primitives to `ScrubCache`:

```cpp
// Compositor (high-frequency on seek; low-frequency for the rest)
void set_scrub_center(ClockTime center_tl);
void set_scrub_geometry(int64_t dense_span_ns      = 20'000'000'000,   // ±10s
                        int64_t dense_interval_ns  =    100'000'000,   // 100ms
                        int64_t coarse_interval_ns =  1'000'000'000);  // 1s
void set_scrub_byte_budget(size_t bytes_per_track  = 512ull << 20);    // 512MB

// ScrubCache primitives (called from VideoTrack)
void set_clip_layout(std::vector<int64_t> timeline_starts_ns,
                     std::vector<int64_t> source_ins_ns);
void set_eviction_center(int64_t center_tl_ns);
void set_byte_budget(size_t bytes);
```

`Editor::play() / pause()` internally toggle a `set_scrub_fill_active(bool)`
fan-out; callers never see it. Defaults are chosen so a caller that invokes
**none** of these new setters gets behaviour equivalent to ADR-0014 on the
demo's short content (the dense window covers the entire ~10s clip).

The legacy CPU fill path is removed:

- `ScrubCache::enqueue_proxy(rgba, w, h)` and the `Pending.rgba` field
- `Editor::enqueue_scrub_proxy` and the `nativeEnqueueScrubProxy` JNI entry
- The Kotlin `NativeEditor.enqueueScrubProxy` wrapper

ADR-0014 already retired the Kotlin filler that produced those RGBA frames;
with this ADR there is no caller left. A future software-decode fallback
(see Open Questions) will route through `enqueue_proxy_texture`, not through
a parallel CPU pipeline.

## Consequences

- **Long content cold-start is constant**: ~1.8s for ~200 dense proxies,
  independent of clip length. ADR-0014's fill scaled linearly with clip
  duration; that scaling is gone. Coarse proxies for the rest of the clip
  stream in afterward, bounded by budget rather than time.
- **Multi-clip tracks**: fill follows the window; clips outside the window
  sit cold but their already-resident proxies survive (until distance-eviction
  takes them). A cross-clip jump still incurs ~100ms of MediaCodec init when
  the new clip's fill source opens.
- **Multi-track**: each track owns 512MB and one paused-state fill codec.
  Two paused tracks ≈ +2 codec instances, still under typical 4-8 device caps.
  Beyond ~3 tracks the per-track budget needs to give way to a global
  allocator (Open Question).
- **Mid-session re-targeting becomes first-class.** When a UI eventually adds
  timeline zoom, calling `set_scrub_geometry(dense_span=2s,
  dense_interval=33ms)` immediately produces denser proxies inside the
  zoomed-in region; existing coarse points in the rest of the clip survive.
  No architecture change for that path.
- **Behavioural backwards compatibility**: callers that never touch the new
  setters get the ADR-0014 experience on short content. The `512`-frame
  count cap is replaced by the byte budget; the GPU fill path
  (`enqueue_proxy_texture`) is unchanged; `lookup_directional` is unchanged.

## Open questions

- **Global byte budget across tracks**: per-track 512MB scales fine for 1-2
  tracks but stresses memory at 4+ tracks. A cross-track allocator that
  reallocates capacity to the actively-scrubbed track is the natural
  follow-up.
- **Parallel fill across clips of one track**: B-strict allows only one fill
  source per track; cross-clip jumps eat ~100ms of codec init. For tracks
  where the user routinely jumps between clips, a bounded "+N parallel fill
  sources" mode would remove that init. Trade-off is steady-state +N codec
  instances during paused-state.
- **Software-decode fallback**: when the device codec cap is hit and the
  fill source can't open, today's behaviour is "scrub still works for
  already-visited regions only" (ADR-0014). A software decode path that
  produces `GL_TEXTURE_2D` directly would close that gap.

## Considered options

- **Pure sliding-window, single density (no coarse layer)**: simpler, but big
  jumps fall back to hold-last-frame for hundreds of ms before any proxy
  lands at the new location. Rejected — the coarse layer at 1s grid is
  inexpensive (its memory cost is what gets evicted first under pressure)
  and materially improves big-jump UX.
- **Two distinct passes (dense pass then coarse pass)**: an earlier framing
  of the same idea. Rejected in favour of the single-stream density-adaptive
  rule because phase boundaries complicate cancellation/restart on window
  changes, and the single-stream version is strictly less code.
- **LRU eviction**: needs a write on every `lookup_directional` (hot path
  during scrub). Distance-from-center gives the same effect for
  sliding-window workloads with zero hot-path writes.
- **Always-alive fill source (option C)**: zero codec re-init cost on
  pause→fill, but violates ADR-0014's "zero steady-state codec instances"
  promise. Rejected unless future multi-clip parallel fill makes us revisit
  the lifecycle anyway.
- **Coarse-first ordering**: appealing intuitively (any seek anywhere has
  *some* proxy within 1s) but pessimises the common case (user pauses, drags
  near current playhead). The single-stream rule lands dense at center first
  by virtue of cursor=0 starting the stream there, then coarse spreads
  outward; the coarse-first version makes the user wait ~3-6s before any
  dense proxy lands.
