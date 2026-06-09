# Retire push video path + scrub API; collapse Editor API

> Ready for AFK. Source: ADR-0004.

## What to build

Retire the legacy single-track preview **push video path** (the q-v-render video
branch and the sink's push render loop) and the separate **scrub API**
(`begin_scrub` / `scrub_to` / `end_scrub`) and `seek_preview`. Collapse the
public Editor surface to **`{prepare, play, pause, seek, step}`** plus
`position` / `duration`. Scrubbing is now "seek/step while paused"; preview is
"play".

## Acceptance criteria

- [ ] Public Editor API is the collapsed set; the removed methods are gone.
- [ ] The push video branch and scrub-specific entry points are removed; no dead code paths remain.
- [ ] Full regression of Req 1–5 passes through the unified path.

## Blocked by

- 0004, 0005, 0006, 0007 (all unified-engine behaviours must be green first)
