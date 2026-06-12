# Explicit track stack as z-order source of truth

> Source: ADR-0010.

## What to build

Make the **declared track list** the single source of truth for z-order, replacing
today's *implicit* z-order (first-seen `track_id` in the flat clip list). The
vestigial `add_track` / `remove_track` (currently populated but never consumed)
become load-bearing: `add_track(id, kind)` declares a track, declaration order is
the z-order (bottom→top), and `kind ∈ {video, audio, effect}`. Clips reference an
already-declared track; the Compositor (video) and Mixer (audio) consume the
declared order.

For back-compat, `add_clip` to an **undeclared** `track_id` auto-appends a `video`
track at the top of the stack, so the existing 0013/0014 demo flow keeps working
unchanged. This slice does not add Effect Track behaviour yet — it only moves the
z-order truth onto the explicit stack so an effect track can later be interleaved.

## Acceptance criteria

- [ ] `add_track(id, kind)` declares a track; declaration order determines
      compositing z-order (later = on top).
- [ ] Existing multi-track preview (0013) and multi-track mix (0014) still work
      with no demo changes (auto-append back-compat path).
- [ ] Explicitly declaring tracks lets the caller control z-order independent of
      clip insertion order (a lower-declared track composites under a
      higher-declared one regardless of which clip was added first).
- [ ] `kind` is carried through to `prepare`; no dead `add_track`/`remove_track`.

## Blocked by

- None - can start immediately (0013 already landed).
