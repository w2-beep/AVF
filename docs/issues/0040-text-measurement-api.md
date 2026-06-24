# 0040 — Text measurement API for the host selection box

Type: AFK

## Parent

ADR-0036 (core exposes a text-measurement API for the host).

## What to build

Because shaping lives in core, expose a measurement API the host calls to draw
the selection box / 文本框 handles without going through the render pipeline.

`measure(TextSpec, project_resolution)` returns the text block's bounding box in
Project-Resolution-normalised coordinates (the same space as Layout). Per-glyph
boxes (for caret/selection/in-place editing) are reserved in the return shape
but v1 only needs the block bound.

## Acceptance criteria

- [ ] Core unit tests assert the measured block bbox for known
      content/font/size/spacing/wrap settings (host-side).
- [ ] The measured bbox matches the rendered text extent at Project Resolution
      (the host can frame the text with it).
- [ ] The API is pure core, callable without a GL context or the compositor.
- [ ] The return shape reserves per-glyph boxes without requiring them in v1.
- [ ] Unit tests + scenario tests stay green.

## Blocked by

- 0034 (text spine: core shaping/layout).
