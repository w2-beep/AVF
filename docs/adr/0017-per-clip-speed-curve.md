# Per-clip Speed as a source-parameterised Speed Curve

To align with 剪映/CapCut "变速", Speed is a **per-clip** property, not a global
playback rate: changing a clip's Speed changes that clip's _derived_ timeline
duration (the trimmed source remapped through Speed), leaving the rest of the
timeline model intact. We model Speed as a **Speed Curve parameterised over
source-time** (a function of normalised source position), with **uniform speed
as the degenerate constant case** so a single engine path serves both. Each clip
precomputes one **monotonic cumulative table** that maps `source-time ↔
timeline-time` in both directions; the Compositor queries it timeline→source to
pick the source frame, and the Mixer queries it the same way and drives
`AudioStretch` at the instantaneous speed of each block.

## Why these choices

- **Per-clip, not global.** Global playback rate (a transport speed wired into
  the master audio clock — what `audio_stretch.h`'s NOTE originally gestured at)
  is a different, smaller feature and does not match the product target. Per-clip
  speed keeps timeline media-time 1:1 with wall-clock, so **the master clock
  (`master_now_ns`) is untouched** — the stretch lives entirely inside the pull
  tree (per `AudioTrackSource`/`AudioTrack`; video frame selection in
  `VideoTrack`). This was a deliberate correction of the header NOTE.

- **Curve over source-time, not timeline-time.** Verified against 剪映/CapCut
  behaviour: editing the curve changes the clip's _output_ duration and anchor
  ("beat") points stay pinned to the footage. Parameterising over source-time
  makes anchors content-stable and the timeline duration a derived integral of
  1/Speed. The cost — the pull tree needs timeline→source, which requires
  inverting the cumulative integral — is paid once per edit by binary-searching
  the precomputed table, which is negligible.

- **Uniform = constant curve.** Committing to the curve-shaped data model now
  (even before curve _authoring_ ships) avoids a later data migration; uniform is
  just a one-value curve and exercises the exact same integral/inversion path.

## One map, one source of truth

The cumulative table is a standalone pure value type (`ClipTimeMap`, built from
`{Speed Curve, source_in, source_out}`) exposing `timeline_duration()`,
`source_at(timeline)`, `timeline_at(source)`, `speed_at(timeline)`. Clip timeline
duration and timeline↔source mapping are computed **only** here and consumed by
`editor::prepare` (extent/overlap validation), `VideoTrack` (frame selection),
`AudioTrack` (source span + per-block stretch ratio) and later the Scrub Cache —
so the three places that today each derive `timeline_end = start + (out - in)`
cannot drift. Uniform speed builds the same map (a straight line); there is no
separate linear fast path.

## Speed range and clamping

Authored Speed is clamped to **`[0.1×, 10×]`** (matching CapCut's curve range) at
the model/authoring layer only. Downstream `AudioStretch` must apply whatever
Speed the model hands it **faithfully and must NOT clamp independently** — video
frame selection and audio stretch are driven by the same Speed, so any clamp
applied to only one side desyncs A/V progressively. (The original
`AudioStretch::set_speed` `[0.25, 4.0]` clamp is therefore widened/removed.)
Extreme speeds degrade audio quality (phase-vocoder smearing) but are never
muted — consistent with CapCut.

## Audio stretch backend & latency

The time-stretch backend is Signalsmith Stretch (already integrated), kept behind
the `AudioStretch` interface so it is swappable (e.g. to a low-latency time-domain
stretcher like Sonic) without touching the pull tree. `presetDefault` has a
~60 ms output latency (120 ms block), which would otherwise appear as a CONSTANT
audio-vs-video offset — NOT drift, and identical in preview and export.

That offset is removed at the source with **pre-roll** (`AudioStretch::prime`,
backed by Signalsmith `outputSeek`/`outputSeekLength`). At every seek / clip
switch — the only points where the stretch session restarts — `AudioTrack`
primes the algorithm with the source region `[P - L, P)` that ENDS at the clip's
landing point `P` (`L = outputSeekLength(speed)` source frames). That region is
the trimmed-away pre-in material, NOT clip output; its warm-up output is what the
algorithm discards, so the first real `process()` output is aligned to `P` and
NO clip content `[source_in, source_out)` is dropped. When fewer than `L` real
frames exist before `P` (clip starts at/near the source head), the pre-roll front
is silence-padded — the only case with a brief startup ramp, at the clip's own
content edge. Pre-roll changes ONLY content alignment, not frame counts
(`process(N)` still returns `round(N/speed)` frames), so timeline duration and
cursor accounting are unchanged. On any pre-roll read failure / when `L<=0`,
`AudioTrack` falls back to a plain `reset()` (the prior latency-offset behaviour),
so it is never worse than before. Switching backends remains a quality/CPU trade,
not required for latency.

## Pitch

Pitch Follow (剪映's "声音变调") is a per-clip flag, **default off = pitch
preserved** (the common path: AudioStretch with no transpose). On, pitch tracks
Speed via a 12·log2(Speed)-semitone transpose. Both go through the one
AudioStretch path (same output frame count = same A/V timing); a pure-resample
fast path for the on-case is a possible later optimisation, not now.

## Scope / non-goals (this decision)

- "Smooth slow-mo" (optical-flow frame interpolation) is **out**: slow motion
  repeats / nearest-samples source frames, no synthesised frames.
- The Speed "beat/anchor" points are distinct from property keyframes
  (position/scale/opacity); this ADR covers only Speed.
- **Authoring is static (before `prepare`).** Speed is a `ClipDescriptor` field;
  changing it is a re-`prepare` + seek, matching 剪映's "sliding the speed bar
  pauses preview". A post-`prepare` paused reconfigure (no decoder teardown,
  needs clip ids + incremental re-resolve + in-core ripple) is deferred — it is
  the cross-cutting "timeline live-edit" topic, not Speed's to pioneer. Ripple of
  following clips on a length change is the caller's responsibility for now.
- Milestones: **M1** = uniform speed end-to-end on the general `ClipTimeMap`
  engine (constant curve); **M2** = curve authoring (multi-point, presets, beat
  align), Scrub Cache under speed _curves_, and the live reconfigure path.
  - M1 follow-up (ADR-0018): the preview decode-ahead/sampling and the Scrub
    Cache fill+eviction are now Speed-correct for **uniform** speed (depth and
    density measured in timeline-time via `ClipTimeMap`). Only the speed-_curve_
    case of the Scrub Cache remains for M2 (it needs the full map handed to the
    cache, which today takes a single per-clip `speed`).
