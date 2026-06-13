# Proxy-backed interactive scrub (immediate proxy, converge to exact)

> Source: ADR-0013. Slice 2 of 2 (the payoff). P1 + R2 ship together — splitting
> them reintroduces a regression (see ADR-0013).
> **Status: implemented** (this branch). Builds verified Android C++ + host +
> demo `.so`; on-device acceptance still to verify with eyes.

## What to build

Make paused interactive seek track the finger using the Scrub Cache, then converge
to the exact decoded frame — the end-to-end "smooth scrub" behaviour.

- **Render-time fallback (P1).** `Compositor::sample_composite(T)` first takes the
  pump's decoded ring frame; if it is within a tolerance of `T` it draws it (exact,
  full-res). Otherwise it draws the nearest Proxy Frame `≤ T` via a new non-blocking,
  read-only `pump->scrub_sample(T)` that reaches through the track to the source's
  Scrub Cache. The decode thread is never blocked by this path.

- **Non-blocking convergent seek + re-present (R2).** The paused-seek path stops
  blocking on `wait_pumps_ready` and presents immediately (proxy-or-exact). The
  timeline worker also wakes on pump frame-ready, so when the exact decode lands it
  re-presents and the picture upgrades from proxy to exact in place. A still finger
  → final decode lands → converges to exact → idle (no spin).

- **Non-preemptive latest-wins in the pump.** An in-flight decode runs to completion;
  if a newer seek superseded it, the result is discarded rather than interrupting the
  codec mid-flush.

- **Seek semantics.** `seek()` is non-blocking and convergent with **no UI scrub/precise
  mode flag** (do not reintroduce `SeekOptions`/`scrub_seek`). `step()` stays blocking
  and exact. Export (lockstep pull) is unaffected.

- **Demo UI.** Remove the progress-bar seek throttle so every drag event issues a
  `seek()`; proxy lookup is cheap enough that vsync is the limiter.

The exact-vs-proxy tolerance is a tuning knob (start ~200ms, validate on device).

## Acceptance criteria

- [ ] Dragging the progress bar (paused) updates the picture in real time from proxies, with no black/white flash and no per-seek freeze. *(eyes-on)*
- [ ] Releasing / holding still converges to the exact full-resolution frame within roughly one decode (~150ms), with no explicit "settle" seek. *(eyes-on)*
- [x] `seek()` no longer blocks the timeline worker on decode; `step()` remains blocking and exact; export output is unchanged.
- [ ] Multi-track timelines scrub without lag (per-track proxy lookup + existing composite path). *(eyes-on)*
- [x] No `SeekOptions`/`scrub_seek` API is reintroduced; there is a single `seek()`. (`Editor::scrub_seek` was previously removed; this slice also drops the demo's `NativeEditor.scrubSeek` and the JNI symbol.)
- [x] Dragging into an unfilled (warm-up) region shows the nearest filled proxy, then corrects to exact when the decode lands — no crash, no black. (Logic: P1 prefers the nearest-`≤T` proxy before falling through to hold-last; black only if proxy AND hold-last AND ring are all empty, i.e. the first sub-second after prepare.)
- [x] Android C++ target builds; host build unaffected.

## Implementation notes

- **VideoTrackPump** (`scrub_sample`, frame-ready callback, non-preemptive
  latest-wins). `do_seek` runs the (blocking) decode to completion, then drops
  the result if a newer seek superseded it (`seq != seek_seq_`). `push_frame`
  fires the installed `frame_ready_cb` outside all locks. `wait_ready` still
  works because the next-up newer seek bumps `ready_seq_` past older `want`s.
- **Compositor::sample_composite (P1).** Per-track: prefer the pump's ring
  frame when within `kExactToleranceNs = 200ms` of `t`; else fall back to the
  track's `scrub_sample(t)`; else hold-last; else black. The proxy is NOT
  promoted to `has_last` so a later tick (when the late decode lands) cleanly
  upgrades the on-screen picture from proxy → exact.
- **Compositor::set_frame_ready_callback** stores + forwards to every pump
  (now and at start_pumps).
- **Editor::timeline_loop (R2).** Wait predicate adds `tl_repaint_request`;
  the seek branch drops `wait_pumps_ready` and presents immediately. A new
  `repaint_only` branch re-presents at `tick_pts_ns` whenever the frame-ready
  callback fires (skipped during play; the play loop already redraws).
  `step()` keeps `wait_pumps_ready` so it stays blocking and exact.
- **Demo.** `EditorActivity` removes the 200ms scrub throttle: every
  `onProgressChanged` calls `e.seek(ms)` directly. `NativeEditor.scrubSeek`
  and `nativeScrubSeek` are removed (one seek API).

## Blocked by

- 0025 (Scrub Cache + background proxy fill). ✓ done.
