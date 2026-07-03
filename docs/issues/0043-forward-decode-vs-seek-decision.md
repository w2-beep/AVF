# get_frame_at: lazy keyframe index + forward-decode-vs-seek cost decision

> Source: ADR-0045 (amends ADR-0002). Slice 2 of 2 — removes the MediaCodec flush
> from nearby forward seeks. Independent of 0042 but naturally lands after it.
> Status: implemented (core predicate host-tested; Android wiring pending on-device verification).

## What to build

Let `get_frame_at(T)` stream forward from the current cursor instead of
flush+seeking to a keyframe when forward decoding is the cheaper of the two, using
a lazily-read keyframe index.

- **Lazy keyframe index.** Expose `FfmpegDemux::floor_keyframe(T)` (nearest
  keyframe pts `≤ T`) backed by FFmpeg's existing `AVStream.index_entries` /
  `avformat_index_get_entry`. Read lazily; **no open-time pre-scan**. If the index
  is empty/unreliable (indexless container), return "unknown" and the caller falls
  back to today's always-seek behaviour.
- **Forward-vs-seek predicate (core, host-testable).** With `K = floor_keyframe(T)`
  and the source frame duration:

  ```
  if T <= cursor:                          seek
  fwd = frames(cursor → T)
  if fwd > MAX_FORWARD_FRAMES:              seek     # hard cap (jank ceiling)
  elif fwd <= FLUSH_EQUIV + frames(K → T): forward
  else:                                    seek
  ```

  Frame counts come from `(T - x) / frame_dur`; no exact packet counting needed.
- **Wire into `get_frame_at`.** On a would-be miss where the predicate says
  *forward* and a valid streaming cursor exists, drive the existing
  `advance_next`/streaming path to `T` (no `begin_flush`, no demux seek, no
  `discard`) instead of the keyframe-seek branch. Everything else (the
  hard-jump/backward case, indexless fallback) keeps today's seek path.
- **Conservative knobs.** `MAX_FORWARD_FRAMES ≈ 1 typical GOP (~30–60 frames)`,
  `FLUSH_EQUIV ≈ 45ms` in frame-equivalents. Tunable, tied to the
  `latency-and-hot-update` targets.

## Acceptance criteria

- [ ] A small forward nudge within the cost bound issues **0 MediaCodec flushes
      and 0 demux seeks** (instrumented flush/seek counters); the frame is still
      exact at `T`. *(needs on-device verification)*
- [x] A forward jump beyond `MAX_FORWARD_FRAMES`, and any backward target, still
      take the keyframe-seek path. *(predicate returns false → seek branch)*
- [x] Indexless container (empty `index_entries`): behaviour is identical to
      today's always-seek path — `floor_keyframe` returns `kClockTimeNone`, the
      predicate degrades to seek. No regression, no crash.
- [x] Host tests: the forward-vs-seek predicate across the boundary edge cases
      (`k==0`; `k≥1` just-over-boundary → forward; `k≥1` far → seek; over the hard
      cap → seek; backward/no-cursor/no-index/unknown-cadence → seek).
- [ ] Android C++ target builds; host build unaffected. *(host predicate compiles
      + passes via clang++; Android build is the user's to run)*

## Implementation notes (as built)

- `FfmpegDemux::floor_keyframe(ClockTime) -> ClockTime` (kClockTimeNone when
  unknown) using the public index API `avformat_index_get_entries_count` +
  `av_index_search_timestamp(AVSEEK_FLAG_BACKWARD)` + `avformat_index_get_entry`
  (no deprecated `index_entries`/`nb_index_entries` field access). A target below
  the first index entry clamps to entry 0. Added `video_frame_duration_ns()`
  (from `avg_frame_rate`, falling back to `r_frame_rate`; 0 when unknown).
- `core/track_source`: `seek_prefer_forward_decode(cursor, T, K, frame_dur,
  max_forward_frames, flush_equiv_frames)` — pure, host-tested. Returns forward
  only when cadence known, cursor valid, `T > cursor`, index known, within the
  hard cap, and `frames(cursor→T) <= flush_equiv_frames + frames(K→T)`.
- `get_frame_at`: on a would-be miss with a valid `forward_primed` cursor and a
  favourable predicate, drives `advance_next_locked` (the streaming path,
  refactored out of `advance_next` so it can run under the already-held
  `get_mu`) in a loop to `T`, then serves the now-cached floor frame via the same
  `cache_floor_is_exact` gate. No `begin_flush`, no demux seek, no `discard`. If
  it fails to land cleanly it falls through to the existing keyframe-seek path.
- Knobs (interim, `video_track_source.cc`): `kMaxForwardFrames = 60`,
  `kFlushEquivNs = 50ms`. Tune on-device (ADR-0045 open question).

## Blocked by

- None (independent of 0042). Recommended to land after 0042 so both changes to
  `get_frame_at` are exercised together.
