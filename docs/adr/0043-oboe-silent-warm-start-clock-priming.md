---
status: accepted
amends: ADR-0011 (preview decode-ahead / composition-rate clock; ADR-0011 rejected an always-on silent Oboe for VIDEO-ONLY timelines — this warm-starts the audio sink that IS in the preview graph, for clock priming only)
---

# Oboe silent warm-start at READY→PAUSED to prime the master clock

## Context

Preview's master clock anchors to the audio device's advancing frame counter
(ADR-0007/0011). But an Exclusive LowLatency Oboe stream does not begin advancing
that counter the instant `requestStart()` returns — a cold start takes hundreds
of milliseconds to actually run.

If the stream is started lazily on the first `play()`, there is a window where
the audio clock cannot anchor. During it the video paces off the wall clock and
runs ahead; when the clock finally anchors at the play cursor the picture must
freeze (~300ms observed) for audio to catch up — the "卡一下" hitch at the very
start of playback.

## Decision

**Warm-start the Oboe stream at `READY→PAUSED` (during prepare/preroll), while
still paused, so the device clock is already advancing by the time `play()`
arms the fade-in. The callback stays drain-only and emits pure silence during the
warm-up because `fade_target_` defaults to 0 (the existing faded-out path), so no
audio is heard. The stream is closed again on `PAUSED→READY`.**

- The first `play()` then anchors instantly, exactly like a warm pause→resume —
  no freeze, no wall-clock run-ahead.
- This does NOT contradict ADR-0011's rejection of an "always-on silent Oboe for
  video-only timelines": that was about synthesising a clock where none belongs.
  Here the audio sink is already in the preview graph; we only prime its device
  clock a few hundred ms earlier, still drain-only and silent.
- Warm-start is best-effort: a failed `requestStart()` is logged and preroll
  still completes; the first play may then see the cold-start hitch it targets,
  but correctness is unaffected.

## Considered options

- **Lazy start on first play() (previous behaviour).** Simplest, but the
  cold-start window desyncs video and forces the ~300ms catch-up freeze.
  Rejected.
- **Anchor the clock off the wall clock until audio warms up, then hand off.**
  The hand-off is exactly the visible freeze; masks nothing. Rejected.
- **Always-on silent Oboe for every timeline (incl. video-only).** ADR-0011
  already rejected this; too broad. This ADR scopes warm-start to prepare-time
  priming of the sink that is genuinely in the graph.

## Consequences

- `change_state_ready_to_paused` opens + warm-starts the stream (silent) and
  returns `Async` (preroll-pending); `PAUSED→READY` closes it.
- Pairs with the existing `fade_target_ = 0` silent-callback path — the warm-up
  produces silence, the fade-in on `play()` is unchanged.
- One more state-machine invariant to preserve: the callback must remain
  drain-only during warm-up (no clock writes from a non-anchored stream).
