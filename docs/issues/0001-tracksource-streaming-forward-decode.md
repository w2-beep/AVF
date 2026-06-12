# VideoTrackSource: streaming forward decode + tick-drain back-pressure

> Ready for AFK. Risk gate for the whole effort (ADR-0004). Source: ADR-0004.

## What to build

Give the VideoTrackSource a **streaming forward-decode** mode so it can serve
real-time playback, not just random-access scrub. When the requested time
advances **monotonically** into already-decoding territory — including across
GOP boundaries — it must keep the running decode going and return frames in
presentation order **without a flush/seek**. The existing seek + whole-GOP
decode path is kept only for **non-monotonic jumps**.

Apply **tick-drain back-pressure**: a single consumer drains one frame at a
time, blitting it and releasing the codec output slot immediately, so the
decoder is throttled to playback rate. The codec Surface output pool must never
starve or deadlock under sustained draining (this is the
`AMediaCodec_releaseOutputBuffer` hazard from ADR-0001).

**Critical constraint — the codec async callback MUST NOT block.** On many AOSP
builds the output callback is delivered on the same Looper that services
`AMediaCodec_releaseOutputBuffer`, so blocking inside the callback (e.g. a
collector that parks on a full queue) wedges the Looper and deadlocks every
concurrent release. Therefore: `CollectorSink::chain()` enqueues and returns
immediately (no wait); back-pressure comes **structurally** from the codec
output pool (it stalls on its own when held buffers aren't released) plus
consumer release timing, NOT from blocking the callback. All codec-slot releases
must happen **outside** the collector mutex (releaseOutputBuffer can block on the
Looper; holding the lock across it deadlocks a `chain()` the Looper is running).
Note: simply sizing the queue larger than the output pool also avoids the hang
(the callback then never fills it), but that silently breaks on a device whose
pool is larger than assumed — the non-blocking callback is pool-size-independent
and is the required fix.

## Acceptance criteria

- [ ] A forward pull from 0 → EOS at frame cadence crosses GOP boundaries with **zero seeks** (instrumented seek counter stays 0 across boundaries).
- [ ] Sustained decode throughput ≥ source frame rate on the target device for 1080p30 and 1080p60 test clips.
- [ ] Runs to EOS with **no deadlock/stall**; the codec output pool never exhausts under sustained drain.
- [ ] The codec async callback never blocks (`chain()` is non-blocking; releases happen outside the collector mutex), verified to be deadlock-free regardless of the device's output-pool size.
- [ ] Returned frame PTS are monotonic and complete for the forward pass (no gaps, no dupes).
- [ ] Non-monotonic jumps still work (existing scrub behaviour unaffected).

## Blocked by

- None — can start immediately.
