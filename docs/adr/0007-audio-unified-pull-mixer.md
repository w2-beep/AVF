---
status: proposed
---

# Audio is a consumer-driven pull Mixer, symmetric with the video pull tree

## Context

ADR-0003 made the video editing core a by-time pull tree ("give me the frame at
T", consumer owns pacing) but explicitly left audio undesigned: "audio has no
place in this video call tree; the audio Mixer and the master clock are a
separate concern, not yet designed." Single-track preview today runs audio as a
single push branch (`demux → adec → asink`), where `asink` (Oboe) is the master
clock. Multi-clip / multi-track editing needs to mix N audio sources, and export
needs the *same* mix produced deterministically off any real-time clock.

## Decision

Audio becomes a **pull Mixer**, symmetric with the video Compositor: the Mixer
exposes "pull the next block of mixed samples" and the **consumer owns the
pacing**, exactly as ADR-0003 framed video.

- **Preview**: a dedicated **audio mix worker** pulls the Mixer (decoding,
  resampling, summing on the worker) and fills the `asink` ring; the Oboe
  callback stays **drain-only** and keeps deriving the master clock from the
  device frame position. The worker is paced by ring free space (back-pressure),
  not by a frame clock. This keeps all decode/mix work **off the real-time audio
  callback** (the callback must never block).
- **Export**: the lockstep export loop is the consumer — it pulls the Mixer for
  the audio block matching each step, with no ring and no real-time clock.

One Mixer implementation serves both, so a clip sounds identical in preview and
export. The legacy push audio branch is retired (the `asink` is fed by the mix
worker, not by `on_chain`).

The Mixer mixes in a **canonical domain** (48 kHz, stereo, float32 interleaved):
each active clip's decoded PCM is resampled into that domain (libswresample) at
the clip's input, summed with a per-clip gain and limited; gaps / not-yet-ready
sources contribute silence. `asink` converts the canonical mix to the device
format on output.

## Considered options

- **Keep audio push for preview, build a separate offline mixer for export.**
  Rejected: two mixing implementations risk preview ≠ export for the same
  timeline.
- **Mix inside the Oboe callback.** Rejected: decode/resample in the real-time
  callback starves the device (under-runs / glitches).
- **Negotiate the mix format from the first clip instead of a fixed domain.**
  Rejected: multi-clip with heterogeneous formats still needs resampling, and a
  fixed domain keeps the summing path a single stable case.

## Consequences

- `AndroidAudioSink` changes from push-fed (`on_chain` writes the ring) to
  pull-fed (the mix worker writes the ring); the Oboe callback and the master
  clock are unchanged.
- The master clock keeps advancing across gaps because the Mixer emits silence
  and the device keeps playing.
- Per-clip audio uses the same bounded-activation budget as video (ADR-0008):
  at most ~2 decoded-sample sources open near a clip boundary.
- This **extends ADR-0003** to audio: "pacing is the consumer's concern" now
  covers the Mixer (preview consumer = the device/ring; export consumer = the
  lockstep loop).
