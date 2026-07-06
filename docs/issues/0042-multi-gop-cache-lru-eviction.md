# GOP Cache: multi-GOP retention + byte-budget GOP-aware LRU eviction

> Source: ADR-0045 (amends ADR-0002). Slice 1 of 2 — the payoff for back-and-forth
> A/B scrub. Ships independently of the forward-vs-seek slice (0043).
> **Status: implemented** — core policy + host tests green (compiled & run via
> clang++). Android `.so` build + on-device acceptance still to verify (per repo
> convention, the device build is the user's).

## What to build

Stop the GOP Cache from discarding every resident frame on a miss, so a
back-and-forth comparison between two distant points (A → B → A) re-hits instead
of re-decoding a just-resident GOP.

- **Keep frames across a miss.** Remove the unconditional `discard_all_frames()`
  in `VideoTrackSource::get_frame_at` (the MISS branch). The seek + decode-to-`T`
  still runs, but previously decoded frames stay resident.
- **Byte budget, not frame count.** Replace `kDefaultCacheBudget = 64` (frame
  count) with a per-`VideoTrackSource` **byte budget** at full source resolution
  (default **512MB** `kDefaultByteBudget`, tunable; ~1–2 typical 1080p GOPs at
  ~8MB/frame — the initial ~192–256MB estimate was too tight to keep both sides of
  an A/B scrub resident). Exact-frame path → no downscale.
- **GOP-aware LRU eviction.** When `resident_bytes > budget`, evict the
  **least-recently-used whole keyframe-group** (GOP prefix `K..T`), not individual
  frames. "Used" = touched by a `lookup`/hit or an insert. Grouping keeps every
  retained byte a still-hittable contiguous prefix and matches re-decode cost.
- **Keyframe boundary tagging.** Mark which cached frames start a group. The
  post-seek first frame is always a keyframe (`seek_landing.is_first`); for
  frames produced by streaming forward (`advance_next`) carry the demux's
  `BufferFlag::KeyUnit` (already set in `ffmpeg_demux.cc`) through to the cached
  frame (decoder → `CollectorSink::Item`, or a `pts → is_key` side map keyed off
  the input packet). No full-file index needed for this slice.
- **Correctness unchanged.** The hit path replaces the single-GOP global
  `has_after(T)` with a **contiguous bracket** (floor's immediate cached successor
  must be adjacent and `> T`, via `cache_next_is_contiguous`) plus
  `cache_floor_is_exact` — a far retained GOP must not satisfy the ceiling, else a
  stale floor is served where the old window would have decoded. Still sets
  `streaming=false` / `forward_primed=false` on a hit (sparse residency → pre-warm
  before play).
- **Forward read-ahead contiguity guard.** Removing the whole-pool discard means
  the streaming read-ahead (`advance_next`'s global `lookup_after`) can now find a
  frame from a far, disjoint GOP when the cursor's true successor is not cached —
  jumping the cursor across a decode hole. Gate the read-ahead through
  `core::cache_next_is_contiguous` (cursor→next gap within a few frame durations);
  a far frame falls through to streaming decode. Host-tested; see ADR-0045
  Consequences.

Pure host-testable policy lives in `core/frame_pool_policy` (GOP grouping,
LRU-by-group selection under a byte budget); only the GL texture lifecycle stays
in `GlFrameCache`.

## Acceptance criteria

- [ ] `A → B → A` (two points ≥ 1 GOP and > floor tolerance apart): the second
      visit to `A` returns via the top-level cache HIT with **0 demux seeks and 0
      codec decodes** (instrumented counters), given both GOP prefixes fit the
      budget. *(eyes-on / on-device)*
- [ ] Resident VRAM stays within the byte budget under a long random-seek stress
      (instrumented `resident_bytes` never exceeds budget; eviction fires).
      *(eyes-on / on-device)*
- [x] Under budget pressure, the **least-recently-used whole GOP group** is
      evicted first (`frame_pool_lru_group` host tests, incl. protected-group and
      middle-protected cases).
- [ ] `seek → play` does not regress: after a hit, play pre-warms and streams
      forward without a stale-cursor stutter (existing `core/track_source` host
      test stays green). *(needs full host build — cmake not available in this env)*
- [ ] Intra-GOP backward scrub within a resident group is still a hit (unchanged).
      *(eyes-on / on-device)*
- [x] Host tests: byte-budget `over_budget` boundary + LRU-by-group selection
      under a byte budget (protected / sentinel / three-group cases). GOP grouping
      is anchored at the post-seek keyframe frame in `get_frame_at`.
- [ ] Android C++ target builds; host build unaffected. *(user's device build)*

## Implementation notes

- `GlFrameCache`: replace the `budget_` frame count with `byte_budget_` +
  `resident_bytes_`; per-frame bytes = `width_*height_*4`. `acquire_slot_` evicts
  by group until the new frame fits (reusing an evicted group's textures where
  `use_count<=1`, same reuse rule as today).
- Track a per-entry `group_id` (keyframe pts) and an LRU stamp; a hit
  (`lookup`/`lookup_after`) bumps the group's stamp. Eviction picks the min-stamp
  group.
- Keep the MISS decode loop's `lookup_exact_lease` skip (now it hits across GOPs,
  saving the OES→2D blit for already-resident frames).
- The per-source byte budget is the interim bound until the global texture
  allocator (ADR-0013/0015/0045 open question) exists.

## Blocked by

- None — can start immediately.
