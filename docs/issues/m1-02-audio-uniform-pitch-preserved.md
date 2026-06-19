# M1-02 — Audio uniform speed (pitch preserved), A/V in sync

## What to build

Bring the audio path under per-clip Speed so a sped clip's audio stays in sync
with its video, with **pitch preserved by default** (Pitch Follow off).

`AudioTrack` owns one `AudioStretch` for the active clip and the clip's
`ClipTimeMap`: at every seek / clip switch it **pre-rolls** the algorithm
(`prime_stretch` → `AudioStretch::prime`) so the first output aligns to the
landing point with no startup latency offset; it pulls raw source-time blocks
from the (unchanged, pure source-time) `AudioTrackSource`, drives
`AudioStretch.set_speed(map.speed_at(block))`, accumulates the stretched output,
and stamps it back in timeline-time. The master clock is NOT touched — per-clip
speed keeps timeline media-time 1:1 with wall-clock; the stretch lives entirely
inside the pull tree. `AudioStretch`'s internal `[0.25, 4.0]` clamp is widened to
`[0.1, 10]` so it faithfully applies whatever Speed the model gives (clamping only
at the authoring layer, else A/V desyncs).

## Acceptance criteria

- [ ] A single clip at 0.5× and 2× plays with audio time-stretched to match the
      video, pitch unchanged.
- [ ] A/V stays in sync for the whole clip (no progressive drift).
- [ ] `master_now_ns` is unchanged and confirmed correct under speed.
- [ ] `AudioStretch` applies the model Speed without independent clamping.
- [ ] Silent / no-audio clips are handled (silence emitted for the derived
      timeline length, stretch bypassed).
- [ ] Pre-roll zeroes the startup latency: at clip start / after a seek, audio
      is aligned with video from the first frame (no constant offset, no drift),
      and no clip content is dropped (pre-roll uses trimmed pre-in source; only a
      clip starting at the source head shows a brief silence-padded ramp).

## Blocked by

- M1-01
