# GL sink: 2D-rooted effect chain for presented textures

> Ready for AFK. Source: ADR-0004.

## What to build

Make the GL video sink apply the configured **effect chain** to externally
presented 2D textures (the VideoTrackSource path), not only to the OES decode path.
Today the external-2D present is a hardcoded passthrough, so a clip with an
effect scrubs un-effected but plays effected — a latent inconsistency that
becomes a visible bug once every displayed frame (play, seek, step) comes from
a VideoTrackSource 2D texture.

Re-root the effect chain at `sampler2D` so a 2D-texture input runs through the
same effect passes as playback (the VideoTrackSource blit replaces the chain's old
`OES → 2D` pass 0). Retire the OES-direct draw for single-track preview.

## Acceptance criteria

- [ ] Presenting a 2D texture for a clip configured with an effect (e.g. grayscale) shows the effect applied.
- [ ] A multi-pass effect chain renders correctly via the 2D-rooted path (FBO ping-pong intact).
- [ ] Passthrough (no effects) renders unchanged.
- [ ] Verifiable today through the existing scrub present path: scrubbing a grayscale clip now shows grayscale (the bug is fixed).

## Blocked by

- None — can start immediately (parallel with 0001/0002).
