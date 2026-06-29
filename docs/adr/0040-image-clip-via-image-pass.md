# Image Clip: a still clip rendered by a stb_image Image Pass

Status: accepted (implemented — `ClipDescriptor::image` / `ImageSpec`,
`ImagePass` (stb_image decode → GL texture), Compositor `inject_image_frames`,
VideoTrack `is_image` black-placeholder path, AudioTrack silence via
`still_duration`)

## Context

An **Image Clip** (CONTEXT "Image Clip") is the second kind of still clip: it
shows a single decoded *image file* for a stored timeline duration, silent. The
still-clip *shape* — stored duration, held picture, silent — was already in
place (ADR-0032 Freeze, generalised by ADR-0036 Text Clip), and ADR-0032
explicitly left image import "unblocked, not built": it would "add its own image
decode path when it lands, not reuse a video `VideoTrackSource`."

The Text Clip (ADR-0036) had already established the exact mechanism an Image
Clip wants: a clip with **no decodable media source** whose picture is
manufactured by a GL pass and *injected* into the compositor's per-track frame
before synthesis, so it then flows through the ordinary Layout / opacity /
composite path like any decoded frame. A Text Clip and an Image Clip differ only
in *where the picture comes from* (rasterized glyphs vs. a decoded file).

Two facts shaped the decode choice:

1. **The bundled FFmpeg cannot open a bare image file.** `thirdparty/ffmpeg`'s
   Android build links no `image2`/`image2pipe` demuxer and no `png`/`webp`
   decoder, so the existing `FfmpegDemux` path cannot decode a `.png`/`.jpg`. A
   new decode path is required regardless.

2. **A single-header decoder is enough.** Phone-gallery stills are JPEG/PNG/
   BMP/GIF; `stb_image` (public domain, one header) decodes all of them to RGBA
   with no build-system friction, versus recompiling FFmpeg.

## Decision

**An Image Clip is a still clip with no media source whose picture is decoded
once by an `ImagePass` (stb_image) into one premultiplied RGBA texture and
injected into the compositor exactly like a Text Pass picture — the still-clip
twin of the Text Clip path, reusing every existing seam.**

- `ClipDescriptor` gains `ImageSpec image` (a `uri`), parallel to `TextSpec
  text`. A non-empty `image.uri` marks an Image Clip (`is_image_clip()`); it
  carries `still_duration > 0` and an **empty `source_uri`** so the demux never
  touches it. `image` and `text` are mutually exclusive.

- **VideoTrack treats it like a Text Clip.** A new `is_image` runtime flag joins
  `is_text` under one predicate `injected_still()` at every "no source to
  decode" gate (fill, activate, prefetch, first_frame, get_frame_at): the track
  emits a BLACK placeholder and opens no decoder.

- **`ImagePass` is the decode half**, mirroring `TextPass`: `render(ImageSpec)`
  decodes `uri` via stb_image, premultiplies alpha (so the "over" blend is
  correct), downscales until both dimensions fit `GL_MAX_TEXTURE_SIZE`, uploads
  one GL texture, and returns a `CachedFrame` (full `base_rect`). It is **keyed
  by `uri`** — each image decodes + uploads once, every later frame is a map
  lookup. GL textures are owned by the pass and freed in `teardown()` with the
  shared FBO context current, identical to the Text Pass lifetime contract.

- **The Compositor injects it.** `inject_image_frames(grid_t, frames)` — a copy
  of `inject_text_frames` gated on `image.uri` — overwrites the active Image
  Clip's per-track black frame with the decoded texture, at every call site
  (preview pull, scrub fill, export). It shares the same frame-aligned
  `clip_active_on_grid` activation gate.

- **Audio is silent** across an Image Clip for free: AudioTrack already treats
  any `still_duration > 0` clip as a silent gap (ADR-0032).

- **The selection box hugs the image directly.** The host probes the file's
  pixel dimensions on import (`BitmapFactory` bounds-only) and stores them as
  the clip's source width/height, so the canvas direct-manipulation box
  (ADR-0003) aspect-fits the picture with no native measure pass (unlike Text,
  which needs `measure_text`).

## Considered alternatives

- **Recompile FFmpeg with the `image2` demuxer + `png`/`webp` decoders.** Decode
  images through the existing `FfmpegDemux` path. Rejected: a heavyweight build
  change (and larger binary) to reach a capability a 7 KLOC public-domain header
  already provides; image decode is a one-shot CPU op that needs none of
  FFmpeg's streaming machinery.

- **Decode in Kotlin (`BitmapFactory`) and upload from the host.** Keeps decode
  off the native side but still needs a native injection point to turn a host
  bitmap into a GL texture in the compositor's share group — i.e. an Image Pass
  anyway — plus a bitmap-bytes JNI crossing per image. Decoding inside the pass
  (where the GL context already lives) is simpler and keeps the Text/Image
  symmetry. Rejected.

- **A first-class image *source* / decoder element** (a `VideoTrackSource`-like
  object). Over-built: an image has no timeline, no streaming, no seek — it is
  one texture. The Text Pass injection seam already models exactly "a clip whose
  picture is manufactured, not decoded from media," so an Image Pass slots in
  with zero new timeline concepts. Rejected.

## Consequences

- **`thirdparty/stb/stb_image.h`** is vendored (public domain), compiled only by
  `image_pass.cc` (`STB_IMAGE_IMPLEMENTATION`), included `SYSTEM PRIVATE` so its
  warnings don't trip `-Wall -Wextra -Wpedantic`.

- **Image Clip composes with Layout transform, opacity, effects, and
  transitions for free**, in Preview and Export — it is an ordinary clip whose
  picture happens to be a constant decoded file, reusing the Text Clip's proven
  injection path end to end.

- **No new timeline or decoder concepts.** The only platform-side deltas are one
  runtime flag (`is_image`, folded into `injected_still()`), one GL pass mirror,
  and one compositor injector mirror.

- **v1 limits:** decode is from a filesystem path (real `/storage` path or
  `/proc/self/fd`), not arbitrary SAF content bytes; animated GIFs show their
  first frame; the image is decoded at import resolution (downscaled only to fit
  `GL_MAX_TEXTURE_SIZE`). All are acceptable for the demo and extendable later.
