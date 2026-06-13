# Per-clip destination rectangle (true Picture-in-Picture)

> Source: needed to make Effect Track `track:<id>` scope (0018) visually
> distinguishable; opacity-only over-blend produces ghost / double-exposure,
> not a real PIP corner window.

## What to build

A per-clip `dst_rect` on `ClipDescriptor` (and its mirror `TrackClip`),
expressed in normalised output space `[0..1]` with a TOP-LEFT origin (UI
convention, the same axis user-facing tools like CapCut use). The Compositor
draws each clip's picture into its `dst_rect` instead of always full-screen,
making the existing track over-blend produce a real corner-window PIP.

Concrete shape:

```cpp
struct ClipDescriptor {
    ...
    struct DstRect {
        float x = 0.0f;   // top-left X in [0..1]
        float y = 0.0f;   // top-left Y in [0..1] (top-down — y grows DOWN)
        float w = 1.0f;
        float h = 1.0f;
        bool is_full_screen() const noexcept;  // {0,0,1,1}
    };
    DstRect dst_rect;
};
```

Default is full-screen, so every existing call site that doesn't set it sees
zero behaviour change. PIP usage is one extra struct literal:

```cpp
clip.dst_rect = {0.65f, 0.05f, 0.30f, 0.30f};   // top-right 30% with 5% margin
```

## Acceptance criteria

- [x] `dst_rect` defaults to full-screen — existing tests / demo recipes
      visually unchanged on a single clip.
- [x] Two clips on different tracks with different rects produce a real PIP:
      bg fills the screen, pip sits in its corner; the corner is sharp (no
      ghost extending outside the rect).
- [x] Per-track Effect Track scope (0018) still works under PIP: a
      `track:pip` grayscale produces a grayscale clip in its corner only.
- [x] Demo UI exposes the rect via a single text field "x,y,w,h"; empty =
      full-screen.

## Non-goals (deliberately deferred)

- **Aspect-ratio preservation** (letterbox / cover modes). MVP STRETCHES the
  source into the rect — same convention as the pre-0024 full-screen blit.
  A future `fit_mode: {Stretch, Letterbox, Cover}` parameter slots in cleanly.
- **Rotation.** Same plan space as transform/scale, but doesn't help the PIP
  story; deferred.
- **Per-track (instead of per-clip) transform.** CapCut and Premiere both
  attach transform to the clip, not the track, since clips can have keyframed
  motion. Per-clip is the model we'll keep keyframing (issue 0020).
- **Single-track preview honouring `dst_rect`.** The single-track fast path
  bypasses the Compositor and writes directly to the surface; making it
  letterbox to a sub-rect would need a Compositor-mode toggle. Multi-track
  preview and (future) Export honour the rect.

## Implementation notes (2026-06-12)

- Implemented as a `glViewport(x, y, w, h)` change inside
  `CompositorFbo::blit_2d_to_rect()`, with a wrapping `blit_2d` that defaults
  to `{0,0,1,1}` so existing callers don't change. UI top-left → GL
  bottom-left y-flip is local to that one method.
- Per-track effect (issue 0018) still runs on a FULL-FBO-sized `effect_tex_`;
  the rect sub-window draw reads the entire post-effect picture and shrinks
  it. Conceptually: **effect first, layout second** — this matches CapCut's
  evaluation order.
- The Compositor clamps malformed rects to `[0..1]` defensively. Out-of-range
  numbers don't error, they're silently clipped. Demo input parser only rejects
  completely malformed text (wrong number count, w/h ≤ 0).
- A multi-track FBO-clear-then-blit is correct for PIP: the FBO is cleared to
  black, the bottom track fills the whole canvas, the corner clip blits into
  its sub-rect on top.

## Blocked by

- 0013 (multi-track video compositing) — without a Compositor running, there's
  nowhere to crop.
