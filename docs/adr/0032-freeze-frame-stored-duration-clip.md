# Freeze frame: a still clip with a stored duration

Status: accepted (implemented — core `ClipTimeMap::freeze` /
`PlacedClipMap::freeze`, `ClipDescriptor::still_duration`, VideoTrack held
serving, AudioTrack silence, Compositor placement)

Amendment (ADR-0036): the field originally named `freeze_duration` was
generalized to `still_duration` — the one still-clip stored-duration field
shared by Freeze and Text Clip. References below predate the rename.

## Context

Freeze (定格) holds a single source frame still for a chosen timeline duration.
剪映's 定格 is *a separate clip, born from the playhead* — the user parks the
cursor on a frame, taps 定格, and a new clip is inserted that shows that one
frame for a chosen duration. It is not a property or mode on the original clip;
the before|Freeze|after split is the host's job (it places three clips). The
engine only needs to provide the Freeze clip. In shape it resembles an imported
image clip: one still picture, a duration the user chose, silent.

Two facts shape the model:

1. **No derived duration.** Every other Clip derives its timeline duration from
   trim span × Speed (ADR-0017). A Freeze's source span is a single instant
   (zero length) but its timeline duration is positive — there is no positive
   Speed and no trim that expresses "hold one frame for N seconds" (Speed→0 is
   both forbidden by `ClipTimeMap`'s non-positive guard and degenerate). So a
   still clip's timeline duration must be **stored**, not derived.

2. **The held frame is just an ordinary decoded frame.** The frame the user
   freezes already comes off the source's decoder during normal playback /
   scrubbing. There is nothing special to manufacture: a Freeze clip can carry
   `(source_uri, source_in)` like any clip and re-decode that one frame on
   demand through the normal path.

The earlier draft of this ADR worried that "a constant time-remap pinned at
`source_in` keeps a `VideoTrackSource` — and therefore a MediaCodec — alive per
Freeze clip" and so rejected it as violating ADR-0008's bounded decoder budget.
**That reasoning was wrong.** VideoTrack only ever holds a *bounded* set of
sources open — the active clip's source, the prefetched next, and a small warm
set — regardless of how many clips the timeline has. A Freeze clip occupies a
decoder slot *only while the playhead is on it*, exactly like any clip; a
timeline with a hundred Freezes still opens only the ~3 sources around the
playhead. There is no per-clip decoder cost to avoid, so the elaborate
transient-decoder machinery the draft proposed solved a non-problem.

## Decision

**A Freeze is an ordinary video clip whose time map is a constant remap and
whose timeline duration is stored. It mounts a normal `VideoTrackSource` (under
the existing bounded decoder budget); the only special behaviour is that
VideoTrack holds the `source_in` frame across the clip's span instead of
streaming forward.**

- `ClipDescriptor` gains `ClockTime freeze_duration` (default `kClockTimeNone`).
  When valid, the clip is a Freeze: it holds the frame at `source_in` for
  `freeze_duration`; `source_out` is ignored.

- The placement/duration math is a **constant time remap**
  (`source_at(·) ≡ source_in`, `timeline_duration = freeze_duration`) — a pure,
  host-testable form of `ClipTimeMap` / `PlacedClipMap` (`ClipTimeMap::freeze`,
  `PlacedClipMap::freeze`).

- **Frame serving is held, not streamed.** For a Freeze clip, `get_frame_at`
  always resolves `source_in` (decoded once, then a cache hit); `advance_next`
  emits the `source_in` frame **once** (stamped at `timeline_start`) and then
  crosses to the next clip rather than decoding source frames forward. The
  Compositor's hold-last then sustains that single picture for the whole span.
  This held-serving branch is the entire platform-side delta; the decoder is
  open but idle (it decodes one frame and stops), and its texture lives in the
  Freeze clip's own source, managed by the existing warm/retire machinery —
  **no transient source, no separate texture owner, no leak.**

- **Audio is silent across a Freeze** (剪映 parity).

### "Still clip" as a shared *shape*, not a shared mechanism

Freeze and a future imported-image clip share a **form** — one still picture, a
stored timeline duration, silent — captured by the *Clip* glossary entry's
"stored duration" exception. They do **not** share a runtime mechanism:

| | picture source | runtime |
|---|---|---|
| **Freeze** | original video `(source_uri, source_in)` | normal `VideoTrackSource`, held serving |
| **Image clip** (later) | an image file | an image-source path (no video decoder) |

Image import is therefore unblocked *conceptually* (the stored-duration shape
and held serving are in place) but remains unbuilt; it will add its own image
decode path when it lands, not reuse a video `VideoTrackSource`.

### Considered alternatives

- **A general "Still Source" subsystem with a recipe + transient one-frame
  decode (the earlier draft of this ADR).** Built a new picture-source kind that
  owns no decoder, resolving a `(source_uri, source_time)` recipe at `prepare()`
  with a throwaway decoder. Rejected: its sole justification — keeping Freeze
  "out of the decoder budget" — rested on the false premise that the budget is
  per-clip. It also introduced a thorny GL-lifetime problem (the decoded texture
  outliving the transient source that made it) for no benefit. Reusing the
  normal video source is strictly simpler and leak-free.

- **Materialise the frame to an image file (PNG) and treat Freeze as image
  import.** Forces an encode + image-decode round-trip and a capture step for
  what is an instant operation in 剪映. Re-decoding one frame from the existing
  source is cheaper and needs no new path. Rejected.

## Consequences

- **"Duration is derived" has a principled exception: a Freeze (and later an
  imported image) stores its duration** (recorded in CONTEXT's *Clip* and
  *Freeze* entries). Code that recomputes a clip's timeline length from
  trim×Speed must special-case stored-duration clips.

- **VideoTrack gains a held-serving branch** for Freeze clips (resolve
  `source_in`, emit once, cross), but no new source kind — it is the ordinary
  `VideoTrackSource` path with forward streaming suppressed.

- **Freeze composes with effects, transitions, Layout, and opacity for free**,
  in both Preview and Export — it is an ordinary clip whose picture happens to
  be constant.

- **Image import is unblocked, not built.** When it lands it adds its own
  image-source path; it inherits the stored-duration shape and held serving but
  not a video decoder.
