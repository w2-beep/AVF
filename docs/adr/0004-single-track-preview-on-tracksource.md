---
status: proposed
---

# Single-track preview runs on VideoTrackSource (streaming), not the push path

## Context

We want a seek that lands on the **exact** target frame and then, on tapping
Preview, **continues playing from that frame with no backward jump**. Today this
is impossible: scrub (frame-accurate, via `VideoTrackSource`) and preview (real-time,
via the linear `demux → vdec → q-v-render → vsink` push path) are **two separate
decoders** that share only the GL sink. Resuming after a scrub forces
`end_scrub` to do a keyframe-accurate `demux->seek`, so playback restarts at the
keyframe `K ≤ T` and the picture jumps backward. The two decoders can never hand
off seamlessly because the playback decoder is never positioned at `T`.

## Decision

For **single-track** preview, retire the linear push video path and drive
preview from `VideoTrackSource::get_frame_at(T)` — the unified by-time pull tree of
ADR-0003. Scrub and preview become the same mechanism differing only in how `T`
moves: scrub jumps `T`; preview steps `T` at frame rate paced off the clock.
Because the same `VideoTrackSource` (with `T` already GOP-cached from the scrub) just
keeps advancing, scrub → preview is seamless from the exact frame.

This requires three things:

1. **VideoTrackSource gains a streaming forward mode.** When `T` advances
   monotonically into the next GOP, it must **not** seek+re-decode the GOP
   (today's `get_frame_at` flush-seeks on every cache miss — a per-GOP hitch
   unfit for real-time). Instead it keeps the demux/decoder streaming across the
   GOP boundary with a small bounded read-ahead. The existing seek+GOP path is
   kept only for **jumps** (scrub, large/backward `T`).

2. **A single timeline-worker thread** owns the `VideoTrackSource` and its shared GL
   context and drives both scrub and preview. The vsink is reduced to drawing
   the shared texture via `present_external_2d` on the display thread; the
   vsink push render thread / `q-v-render` are retired for single-track preview.

3. **Audio stays the push master clock.** Audio remains `demux → adec → asink`
   with `AndroidAudioClock` as master; the video pull loop paces `T` off it. On
   resume, audio seeks to `≈T` (AAC is ~frame-accurate). The multi-track audio
   **Mixer** (ADR-0003) stays out of scope.

4. **The Editor API collapses to one timeline-cursor model.** Because preview,
   seek, and frame-step are all just "how `T` moves", the public surface becomes
   `{prepare, play, pause, seek(T), step(±n)}` (plus `position`/`duration`).
   `prepare` is split out from `play` so a fresh clip can be seeked/stepped
   **before** any playback (the "import → seek without preview" case).
   `begin_scrub`/`scrub_to`/`end_scrub` and `seek_preview` are **retired** as
   user concepts: scrubbing is now "seek/step while paused", preview is "play".
   `seek(T)` is state-dependent — paused: land on the exact frame and hold;
   playing: land and auto-resume from `T`. Exact frame-step needs VideoTrackSource
   neighbor primitives (`step_forward`/`step_backward`), not a fixed ms offset,
   so it is correct on variable-frame-rate content.

This **refines ADR-0002**, which sequenced single-track playback onto VideoTrackSource
*last*; we are pulling that milestone forward because seamless seek→preview is
the immediate requirement and cannot be met by the two-decoder split.

## Considered options

- **Keep the split, accept the keyframe jump** (today's `end_scrub`). Rejected:
  the backward jump on resume is exactly the UX we are removing.
- **Keep the split, hide the seam (freeze-frame + frame-accurate clip).** The
  scrub frame stays on screen while the push pipeline re-seeks, drops `pts < T`,
  and takes over at `T` (reusing the deferred-play `AsyncDone` machinery).
  Rejected here because it preserves the two-decoder split we want gone — kept on
  record as the lower-risk fallback if streaming-from-VideoTrackSource underperforms.
- **Facade over two engines** (push streams, VideoTrackSource jumps, one by-time
  interface). Rejected: same split, just hidden behind an interface.

## Consequences

- **Back-pressure must NOT block the codec callback (the ADR-0001 deadlock,
  re-solved).** The async output callback is delivered, on many AOSP builds, on
  the same Looper that services `AMediaCodec_releaseOutputBuffer`. So **any**
  blocking wait inside the callback (e.g. `CollectorSink::chain()` parking on a
  full queue) wedges that Looper and deadlocks every concurrent release —
  including `begin_flush()`'s own releases. An earlier draft of this ADR proposed
  exactly that ("safe because consumer ≠ Looper"); it is **wrong**, because the
  hazard is the codec's internal Looper serialization, not our mutexes. Resolved
  discipline:
  - `chain()` is **non-blocking**: enqueue and return immediately, never wait on
    queue space.
  - **Back-pressure is structural**: the codec can hand out at most its
    output-buffer pool before it runs dry, and a held buffer only returns to the
    pool when the consumer `pop()`s + `release_slot()`s it. The queue is thus
    naturally bounded by the pool; when the consumer stops draining, the codec
    stalls **on its own** (no free output buffer) with **no parked callback**.
  - **Tick-drain / park-full** still holds: the worker pops one frame per clock
    tick (blit → present → release), throttling the codec to playback rate via
    release timing rather than via blocking. **Pause** stops the tick; the codec
    parks full and resumes instantly. `cap_` is now only a soft hint for a future
    input-side high-watermark, not a hard limit.
  - All codec-slot releases (`begin_flush`, `FlushStart`, `stop`) drain the queue
    under `mu_` then release **outside** the lock — `releaseOutputBuffer` can
    block on the Looper, and holding `mu_` across it would deadlock a `chain()`
    the Looper is running. **Seek/jump** remains the only flush path
    (`begin_flush()` + seek). Because the cache blits to an owned 2D texture and
    releases the codec slot immediately, held slots ≈ collector depth, so
    read-ahead is decoupled from the pool.
- **The draw path unifies on a 2D-rooted effect chain.** Today effects live only
  on the OES path; the scrub `present_external_2d` path is a passthrough — so a
  clip with effects scrubs un-effected but plays effected (a latent bug). Since
  play/seek/step now all present a VideoTrackSource 2D texture, the effect chain is
  re-rooted at `sampler2D` (the VideoTrackSource blit replaces the chain's old
  `OES→2D` pass 0) and the OES-direct draw is retired for single-track. This
  makes paused and playing frames identical **and fixes the scrub-no-effects
  bug**. Per-frame cost ≈ one extra full-screen copy; deep-GOP VRAM is avoided by
  keeping only a **shallow ring** in streaming mode (enough for short step-back).
- **Seek-while-playing converges A/V audio-first.** A jump becomes two
  independent seeks (video via VideoTrackSource's demux, audio via the audio-branch
  demux). Resolved: the audio seek re-anchors the master clock; the video jumps
  and **freezes on the exact `T` frame**; the timeline worker gates the paced
  forward advance on the audio clock passing the `apply_audio_pll_` rebase-grace
  window. A brief mute + freeze at the jump is accepted; sub-frame offset is
  corrected by the existing PLL. This reuses the `Player::seek` + rebase-grace
  pattern wholesale.
- **Performance is the gating risk**, not audio: streaming forward decode must
  sustain frame rate across GOP boundaries with the read-ahead. If it can't, fall
  back to the freeze-frame handoff option above.
- Multi-track preview/export and the audio Mixer remain future work; this ADR is
  scoped to single-track.
