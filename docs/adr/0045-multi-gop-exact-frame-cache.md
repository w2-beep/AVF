---
status: proposed
amends: ADR-0002 (single-GOP eviction → multi-GOP LRU; adds forward-vs-seek decision)
---

# Multi-GOP exact-frame cache + forward-vs-seek decision for back-and-forth scrub

## Context

`VideoTrackSource::get_frame_at(T)` serves the **exact decoded-frame** path (the
random-access frame provider — the GOP Cache). ADR-0002 specified a **single-GOP**
window: "on a miss it seeks to the keyframe and decodes the whole GOP into the
pool ... **evicting the previous GOP**", and explicitly accepted the cost:
"Backward scrub is cheap only within the cached GOP window; far-backward across
GOPs still re-decodes."

The concrete pain is **back-and-forth comparison between two distant points**
(A/B), which is not the interactive-drag case the Proxy Frame / Scrub Cache
(ADR-0013/0014/0015) already solves — it is the exact-landing case (committed
seek, frame-step) with no proxy layer over it:

```
seek A → decode GOP_A
seek B → MISS, discard GOP_A, decode GOP_B
seek A → MISS, discard GOP_B, RE-DECODE GOP_A   ← A was just resident
```

Every hop pays a full keyframe-seek + partial-GOP decode even for a GOP decoded
moments ago, because today's code discards the entire pool on every miss
(`GlFrameCache::discard_all_frames()` in `get_frame_at`), faithfully implementing
ADR-0002's single-GOP eviction.

Two facts make a better policy cheap and safe:

- **Cached frames are independent textures.** Each decoded frame is blitted off
  the codec into its own owned `GL_TEXTURE_2D` and the codec slot is released
  immediately (`acquire_slot_`). There is **no inter-frame decode dependency**
  between cached frames — decode always restarts at a keyframe. So retaining a
  sparse / multi-GOP set is correctness-safe; a "hole" only affects the *hit
  decision*. That decision is guarded by a **contiguous bracket** (the floor's
  immediate cached successor must be adjacent — same decoded run — and `> T`) plus
  `cache_floor_is_exact` (100ms floor tolerance). The bracket replaces the old
  single-GOP `has_after(T)`: a *global* "any cached frame after T" would be
  satisfied by a far GOP and serve a stale floor where the single-GOP window
  would have decoded the exact frame (see Consequences).
- **The demux already tags keyframes** (`BufferFlag::KeyUnit`, `ffmpeg_demux.cc`)
  and FFmpeg already carries a keyframe index for indexed containers
  (`AVStream.index_entries`), so both GOP grouping and a floor-keyframe lookup are
  available without a full-file pre-scan.

## Decision

Revise ADR-0002's single-GOP window into a **multi-GOP, byte-budgeted, GOP-aware
LRU** GOP Cache, and add a **forward-vs-seek cost decision** to `get_frame_at`.

### 1. Retention: multi-GOP, GOP-aware LRU

- On a miss, **do not discard the whole pool.** Keep previously decoded frames.
- Eviction granularity is the **keyframe-group** (one GOP prefix `K..T`): evict
  the least-recently-used whole group first. Grouping is not for correctness (the
  gates already handle holes) but for **VRAM efficiency** — retained bytes stay a
  contiguous, still-useful prefix — and to match re-decode cost (revisiting any
  frame of an evicted group re-decodes from `K` anyway).
- The existing hit path is unchanged: a hit still sets `streaming=false` /
  `forward_primed=false` (the cache around a jumped-to point is sparse, so a
  following play must pre-warm).

### 2. Budget: bytes, full resolution, ~2–4 GOPs/source

- Replace the **frame-count** budget (`kDefaultCacheBudget = 64`) with a **byte
  budget** at **full source resolution** (these are the *exact* frames; a
  committed landing must stay pixel-accurate, so no downscale here — downscaling
  is the Scrub Cache's job, not the GOP Cache's).
- Default **512MB** (`kDefaultByteBudget`, tunable via `set_byte_budget`) — enough
  that an A/B pair both stay resident across each other's decode. A full-res 1080p
  RGBA frame is ~8MB, so 512MB holds ~1–2 typical GOPs at 1080p; the earlier
  estimate of ~192–256MB assumed shorter GOPs / lower resolution and proved too
  tight to keep both sides of an A/B scrub resident in practice. The number is a
  single tunable, not a correctness bound (over-budget only evicts the coldest
  GOP, never a frame needed for the current landing).
- This is **per `VideoTrackSource`**, so multi-clip / multi-track sums up. It must
  be brought under the **global texture-memory budget** that ADR-0013/0015 already
  flag as an open question (that "preview `GlFrameCache`" is exactly this GOP
  Cache). Until that allocator exists, the per-source byte budget is the bound.

### 3. Keyframe index: FFmpeg's, lazy, graceful degradation

- Read the keyframe index from FFmpeg's existing `AVStream.index_entries` /
  `avformat_index_get_entry`, **lazily** (no open-time pre-scan, no import
  latency).
- If the index is empty / unreliable (indexless containers), **degrade to
  today's behaviour**: always seek to the keyframe, single hop — the optimization
  is a pure win-when-available, never a regression.
- The index powers two things: GOP grouping for eviction (§1) and the
  forward-vs-seek decision (§4).

### 4. Forward-decode vs seek: a cost decision, not a keyframe count

Forward decoding from the current cursor is always correct and, when the cursor
is near `T`, cheaper than a flush + keyframe seek. The decision is a **frame-cost
comparison**, with `K = floor_keyframe(T)`:

```
if T <= cursor:                         seek   # backward → seek (a resident
                                               # frame already returns via the
                                               # top-level cache HIT earlier)
fwd = frames(cursor → T)
if fwd > MAX_FORWARD_FRAMES:             seek   # hard cap: interaction jank ceiling
elif fwd <= FLUSH_EQUIV + frames(K → T): forward
else:                                    seek
```

- `k == 0` (K ≤ cursor) ⇒ `frames(K→T) ≥ frames(cursor→T)` ⇒ forward always wins.
- `k ≥ 1` (K between cursor and T) ⇒ seek decodes fewer frames but pays a flush;
  forward wins only when the cursor is within `FLUSH_EQUIV` of the boundary `K`
  (i.e. just barely crossed it).
- The **hard cap** `MAX_FORWARD_FRAMES` is mandatory: even when the cost formula
  narrowly favours forward, never let one interaction decode an unbounded span.

Conservative starting knobs (tunable, tied to the `latency-and-hot-update`
targets): `MAX_FORWARD_FRAMES ≈ 1 typical GOP (~30–60 frames)`, `FLUSH_EQUIV ≈
45ms` expressed in frame-equivalents.

## Considered options

- **Keep single-GOP (ADR-0002).** Rejected for A/B: the canonical back-and-forth
  comparison re-decodes a just-resident GOP on every hop.
- **Plain frame-count LRU (no GOP grouping).** Simpler, and correctness-safe
  (independent textures), but under budget pressure it can strand isolated frames
  whose neighbours were evicted — VRAM held for frames that no longer form a
  useful hittable prefix. GOP-group eviction keeps every retained byte useful.
- **Distance-from-center eviction (like the Scrub Cache, ADR-0015).** That metric
  suits a sliding *drag* window with a 60Hz hot lookup; the GOP Cache is queried
  per discrete seek/step (low frequency), so LRU's per-lookup write is negligible
  and matches "recently compared points stay resident" better than a single
  center.
- **Downscale the GOP Cache to fit more GOPs.** Rejected: it is the *exact*-frame
  path; a committed landing must be pixel-accurate. Downscaled previews are the
  Scrub Cache's role.
- **Full-file keyframe pre-scan at open.** Rejected: adds import/open latency for
  a benefit FFmpeg's existing index already provides on the common (indexed)
  containers.
- **Forward-decode by raw keyframe count `k` / fixed frame distance `N`.**
  Rejected: `k`/`N` are proxies for the real quantity (frames to decode). The
  cost formula subsumes both and is correct at the boundary edge case.

## Consequences

- **A/B (and multi-point) back-and-forth becomes a cache hit** once each point's
  GOP prefix is resident and survives the other's decode — the top-level
  `get_frame_at` HIT returns with no seek, no decode.
- **Steady-state VRAM rises** from ~1 GOP to the per-source byte budget; this is
  the trade ADR-0002 deferred. It makes the global texture-budget allocator
  (ADR-0013/0015 open question) a prerequisite before many-track / long-timeline
  use, not just a nice-to-have.
- **Nearby forward seeks skip the flush** (stream forward within the cost bound),
  removing a MediaCodec flush (~30–80ms) from the common "nudge forward a little"
  interaction.
- **The HIT bracket must be same-region, not global.** `has_after(T)` (any cached
  pts `> T`) was safe only because the single-GOP window held one contiguous run.
  With multi-GOP retention a far GOP satisfies it, so the top-level HIT could
  return a floor up to the 100ms tolerance stale where the old window would have
  MISSed and decoded the exact frame at `T`. The HIT gate therefore requires the
  floor's immediate cached successor to be contiguous (`cache_next_is_contiguous`)
  and `> T`, restoring the "floor genuinely brackets T within its own decoded run"
  guarantee. Frame accuracy is unchanged from ADR-0002.
  - **Clip-end exception.** The successor requirement over-rejects at the source's
    LAST frame: there `lookup_after` fails not because of a hole but because no
    later frame exists, so a bracket-only gate re-decodes the final frame on every
    revisit. A back-and-forth scrub whose turn-around sits on that frame (a
    transition tail at the clip end) then paid a full flush+seek+decode (~230ms) —
    and showed a proxy — on each pass (observed as transition "jitter"). The gate
    therefore also accepts the floor when it is within a frame-gap of the source
    duration (`hit_pts + max_gap >= duration`); `cache_floor_is_exact` still
    requires `target≈floor`, so a genuine mid-clip hole (floor far from `T`) is
    unaffected and still MISSes. This is exact (the last frame IS the answer for
    any `T ≥ it`), so frame accuracy is preserved.
- **Forward read-ahead must be contiguity-checked.** With multiple disjoint GOP
  prefixes resident, the streaming read-ahead (`advance_next`'s `lookup_after`,
  a *global* "smallest cached pts > cursor") can land in a far GOP when the
  cursor's true successor is not yet cached. Serving it would jump the cursor
  across a decode hole (frame skip / seek→play desync). The read-ahead therefore
  gates the result through `cache_next_is_contiguous` (cursor→next gap within a
  few frame durations); a far frame falls through to streaming decode, restoring
  the pre-multi-GOP behaviour where a hole meant "decode forward". The top-level
  HIT path is unaffected — it returns the exact floor (`cache_floor_is_exact`)
  and does not advance the cursor.
- **No new invalidation surface.** The GOP Cache is per-`VideoTrackSource` and
  source-time keyed, so it survives a Timeline Reconcile (trim / move / Speed —
  timeline-time changes, source pixels do not) and is torn down with its source
  on a source replacement (Reverse toggle). Same lifetime as today.
- **Pure win-when-available.** Indexless containers and over-budget pressure both
  degrade to today's single-hop seek behaviour; nothing regresses below ADR-0002.
- Host-testable policy pieces (GOP grouping, LRU-by-group selection, the
  forward-vs-seek predicate) live in `core/` alongside `frame_pool_policy` /
  `track_source`; only the GL lifecycle stays in `GlFrameCache`.

## Open questions (deferred)

- **Global texture-memory allocator** across all GOP Caches + Scrub Caches
  (inherited from ADR-0013/0015). The per-source byte budget is the interim bound.
- **Final knob values** for `MAX_FORWARD_FRAMES` / `FLUSH_EQUIV` and the byte
  budget, pending on-device measurement of flush vs single-frame decode cost.
- **GOP-aware eviction vs cheap keyframe tagging**: whether to consume FFmpeg's
  index for grouping or tag each cached frame's keyframe flag as it flows
  (`seek_landing.is_first` already identifies the post-seek keyframe). An
  implementation choice under this ADR, not a separate decision.
