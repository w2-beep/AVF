---
status: accepted
amends: ADR-0004 (single-track preview assumed the preview Surface was set once before prepare(); this allows live detach/reattach)
---

# Live preview Surface rebind (detach / reattach without tearing down the editor)

## Context

The preview Surface was originally handed to the video sink once, before
`prepare()`, and lived for the whole session. But an Android `SurfaceView`'s
Surface is destroyed and recreated constantly during normal use: rotating the
device, backgrounding the app, opening a media picker / another Activity, or the
host relaying out the timeline UI. Each of those destroys the `ANativeWindow` the
EGL window surface was created from.

With a set-once model the only recovery was a full editor teardown + rebuild
(cold start: reopen every decoder, re-upload every atlas, black flash). Worse,
drawing into or swapping a dead window deadlocks/aborts the BufferQueue. We need
to swap the underlying window **live**, on the running render thread, keeping the
GL context and every texture intact.

## Decision

**`AndroidGLVideoSink::rebind_display_surface(window)` swaps the EGL window
surface live. The host may call it any time (including a null window to detach);
the render thread applies it via `apply_rebind_()`: make the context current-less,
destroy the old window surface, and — for a non-null window — create a new window
surface on the SAME shared EGL context and re-present the last frame. A null
window leaves the sink surfaceless; swap sites skip while
`egl_surface_ == EGL_NO_SURFACE`.**

- **Context + textures survive.** Only the window surface is destroyed/created;
  `egl_context_` and every GL texture (Compositor output, scrub texture, atlases)
  stay valid, so reattach re-presents `scrub_tex_` immediately with no redecode.
- **Thread ownership.** The host sets `rebind_window_` under `rebind_mu_` and
  arms `rebind_pending_`; the render loop drains it
  (`rebind_pending_.exchange(false)` → `apply_rebind_()`) so all EGL calls run on
  the one thread that owns the context. The host must `ANativeWindow_acquire`
  before handoff and detach (null) before destroying the Surface.
- **Robust attach.** `apply_rebind_` retries `eglCreateWindowSurface` /
  `eglMakeCurrent` a bounded number of times (a just-appeared Surface can briefly
  reject); on persistent failure it stays surfaceless and recovers on the next
  rebind rather than spinning or aborting.
- **Detached while playing** shows the frozen last frame (compositor keeps
  ticking); foreground/reattach restores the picture via the re-presented
  scrub texture.

## Considered options

- **Set-once Surface + full rebuild on Surface loss.** Simple, but black-flashes
  and reopens every decoder on rotation / background / picker return — the common
  case. Rejected.
- **Recreate the whole EGL (display + context + surface) on rebind.** Loses every
  texture (atlases, scrub, compositor output) → redecode + re-upload. Rejected in
  favour of swapping only the window surface on the kept shared context.
- **Draw into the old window until the new one arrives.** Deadlocks the dead
  BufferQueue. Rejected; detach to surfaceless and skip swaps instead.

## Consequences

- `set_preview_surface` / `set_display_surface` gain a live sibling
  `rebind_display_surface`; `Editor::rebind_preview_surface` threads it through.
- The host contract is: acquire the `ANativeWindow` before handoff, detach with
  null before the Surface is destroyed. Background ⇒ expect a frozen last frame
  until foreground rebind.
- Teardown while detached may skip explicit `glDelete*` (surfaceless); the CPU
  handles are still zeroed. `CONTEXT.md` gains a "Preview Surface" entry.
