# Pull-mode scheduling via a dual-mode Queue

## Context

The editing module needs multi-track compositing, file export, and
frame-level timeline scrubbing (including backwards). All three are awkward to
express in the framework's push-only data path: the compositor must align N
inputs at one output timestamp, and scrubbing needs "give me the frame at
source-time S" — i.e. random access — neither of which is a natural push.

## Decision

Add **pull** as a first-class pad scheduling mode alongside the existing push.
Consumers can then pull "next frame in order" (the video sink ← `q-v-render`)
or, later, "frame at time T" (the compositor ← a random-access `VideoTrackSource`).

The generic `Queue` becomes **dual-mode**:

- **push** — starts its `Task`, which drains the queue and pushes downstream
  (today's behaviour, used by the linear preview/playback path).
- **pull** — starts no `Task`; the downstream consumer calls a getrange on the
  src pad, which pops the next ordered `Item` (buffer or event) and blocks
  until one is available or the queue is flushing.

Mode is chosen **explicitly** by the pipeline builder (`queue->set_mode(...)`),
not via GStreamer-style activation negotiation, because the editor owns its own
topology and explicit wiring is far less code.

`q-v-render` is **retained** as the buffer that decouples the codec's async
Looper (which pushes in, non-blocking) from the consuming render thread (which
pulls out). The GL sink's *internal* depth-1 handoff queue is removed once its
EGL render thread pulls from `q-v-render` directly.

## Considered options

- **Push-aggregator compositor** (what GStreamer ships). Rejected for the
  editing core: it does not serve frame-level random-access scrubbing cleanly,
  which is a near-term requirement.
- **End-to-end pull, making the GL sink the pull driver.** Rejected: it would
  discard the carefully tuned, deadlock-fixed preview render path.

## Consequences

- `Pad`/`Element` gain a getrange/pull path; today only `chain_fn` (push)
  exists. `PadMode { Push, Pull }` is already stubbed in `pad.h`.
- The previously fixed `AMediaCodec_releaseOutputBuffer` deadlock stays fixed
  **only** because `q-v-render` remains non-blocking toward the codec Looper.
  Removing `q-v-render`, or back-pressuring its push side from the codec path,
  re-opens the deadlock.
- Scrubbing performance depends on a per-track bounded decoded-frame cache;
  pull mode alone does not make backward decode cheap.
