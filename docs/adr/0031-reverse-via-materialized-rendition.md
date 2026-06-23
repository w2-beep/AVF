# Reverse: a pre-rendered reversed rendition, not live reverse decode

Status: accepted (implemented — core `mirror_reversed_trim`, Android
`materialize_reversed_rendition`, `Editor::set_work_dir` /
`materialize_reversals`, prepare() swap)

## Context

Reverse (倒放) plays a clip's trimmed source span backwards. Modelled as a
per-Clip `reversed` boolean (CONTEXT: *Reverse*), conceptually a mirror on the
clip's source-time axis — NOT a negative Speed, because `ClipTimeMap` guards
non-positive Speed to keep video frame selection and audio stretch from
diverging (ADR-0017).

The hard part is the decoder. Every video codec decodes a GOP strictly forward
from its keyframe; producing frames in *descending* source order means, for each
backward step that crosses a GOP, a seek-to-keyframe + decode-the-whole-GOP
burst (`VideoTrackSource::get_frame_at` already does exactly this on a cache
MISS). Continuous reverse playback is therefore a chain of per-GOP seeks. Worse,
the entire decode-ahead substrate is forward-only: the pump's prefetch ring,
`forward_primed`, `advance_next`, and the Scrub Window all assume increasing
time. Making *live* reverse smooth would mean building a parallel reverse-aware
prefetch stack (prefetch the *previous* GOP into a second cache) — new surface
in the exact layer (`video_track_pump` / `video_track_source`) that has been the
most bug-prone.

## Decision

**Reverse is realised by materialising a reversed rendition of the source (B),
not by reversing live (A).** When a clip has `reversed = true`, the engine
produces — once, offline — a normal media file whose frames (and audio) run in
reverse, then the clip plays that file *forward* like any other clip.

- **Design P — whole-source, declarative, lazy.** `reversed` stays a declarative
  Clip property (serialisable, undoable, composes with Speed / trim / effects /
  transitions). The engine reverses the **whole source** once, keyed by
  `source_uri`, so trim and Speed remain live (changing them never re-encodes).
  The chosen alternative was Design O (an imperative `reverse()` that bakes only
  the trimmed span into a new source) — rejected because it is the engine's first
  imperative bake operation, foreign to the value-typed Clip model, and its
  transcode-saving only matters for long-source/short-clip cases that are rare
  for phone media.

- **Audio is bundled into the reversed file.** Because a Clip has a single
  `source_uri` for both streams, the reversed rendition carries reversed video
  *and* reversed audio; the clip reads both normally. Live sample-reversal of
  audio (lossless, cheap) was rejected because it would force one clip's video
  and audio onto different URIs and reintroduce a reverse-aware live path. One
  AAC generation hop is accepted (video is re-encoded regardless).

- **Materialisation is host-triggered and async (5-EAGER).** A dedicated call
  mirroring `start_export` — `Editor::materialize_reversals(progress, done)` —
  reverses every `reversed` clip lacking a cached rendition and reports progress
  (剪映's "Reversing… X%"). `prepare()` stays fast and predictable: it maps
  reversed clips to their cached file, and fails fast if a reversed clip's
  rendition is missing. "Lazy" means *the engine* produces the file, not that
  production is deferred into `prepare()`.

- **Cache: keyed by `source_uri`, host-owned lifecycle.** The reversed file is
  written to a host-provided work dir (`Editor::set_work_dir`) as
  `<work_dir>/reversed/<hash(source_uri)>.mp4`; an existing file is reused (so
  repeated prepares are free). The engine is stateless about the file's lifetime
  — cleanup is the host's (it is the app's own cache dir).

- **Integration is entirely at `prepare()`; core is untouched.** The reversed
  file R has the source duration D, and source-time `t` lives at `D - t` in R. So
  a `reversed` clip needs only: swap `source_uri` → R, and mirror the trim
  interval `[source_in, source_out] → [D - source_out, D - source_in]`. Then it
  is an ordinary forward clip. `ClipTimeMap` / `PlacedClipMap` / `Compositor` /
  `VideoTrack` are unchanged, and Reverse composes with Speed / transitions /
  effects for free. The offline reverse encoder reuses the existing
  encoder + mux elements (now the shared `EncodeSink` write-out端) and samples
  the source backward via `VideoTrackSource::get_frame_at` on an fps grid (from
  the source's tail toward its head) to emit frames in reverse — almost no new
  decode code.

## Consequences

- **First time the engine writes intermediate media.** Until now the editor only
  composited live sources and exported the timeline; it never produced derived
  source files. This is the load-bearing turn: a `work_dir`, a temp-file naming
  scheme, and an offline single-source reverse-encode pipeline now exist.

- **Preview == Export holds trivially** — both read the same forward reversed
  file, so the frame-identity invariant needs no special reverse handling.

- **Generation loss** (video, and one AAC hop for audio) is inherent to B and
  accepted. A near-lossless intermediate could reduce it later if it matters.

- **Whole-source reverse can be wasteful** for a very long source used by a short
  clip (it reverses the whole file, larger temp, first-use latency). Accepted as
  the price of keeping trim/Speed live; an opt-in span-scoped reverse could be
  added later without disturbing the property model.

- **Live reverse (A) is explicitly deferred.** If real-time scrub-quality reverse
  is ever required, a reverse-aware prefetch stack can be added; B does not
  preclude it.
