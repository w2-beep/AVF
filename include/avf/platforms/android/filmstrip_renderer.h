// FilmstripRenderer — the engine-side GPU renderer for the Timeline Filmstrip
// (ADR-0044). It owns a SECOND output window (the Filmstrip Surface) beside the
// Preview Surface, in the same shared-EGL group as the Compositor / sink, and
// tiles Filmstrip Cache thumbnail textures into it per a host-pushed layout.
//
// Threading / GL: like AndroidGLVideoSink, a dedicated render thread OWNS the
// window EGLSurface and context; the host-facing setters only stash + wake it.
// The context SHARES with the Compositor's sink context so the render thread can
// bind Filmstrip Cache textures (GL_TEXTURE_2D in the shared group) with no copy.
//
// Lifecycle mirrors the Preview Surface rebind model (ADR-0042): set_surface with
// a live window attaches (or swaps) the EGLSurface on the render thread; nullptr
// detaches on a surface-destroyed callback so no draw targets a dead window.
//
// v1 (this file) brings up the surface + render thread and clears to a debug
// colour to validate the whole pipeline (host Surface → engine GL → present).
// Tiling (layout + Filmstrip Cache lookups + textured quads) is layered on next
// via set_layout()/the draw callback.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace avf {
namespace android {

struct TextureLease;  // video_track_source.h (kept out of this header)

// One thumbnail to tile into the Filmstrip Surface: a GL 2D texture drawn into a
// destination rect in SURFACE pixels (top-left origin, y-down). `lease` keeps the
// (Filmstrip Cache-owned) texture alive while the quad is drawn and presented,
// even across a concurrent eviction. Built by the frame builder (the Compositor)
// on the render thread with the GL context current.
struct FilmstripQuad {
    uint32_t texture = 0;
    float    dst_x = 0.0f, dst_y = 0.0f, dst_w = 0.0f, dst_h = 0.0f;
    // Source UV sub-rect (0..1, top-left origin) sampled from the texture. Lets
    // the builder centre-crop a thumbnail into a cell of a different aspect
    // (fill, no letterbox/stretch) — the default [0,1]x[0,1] draws the whole
    // frame. u1/v1 are the far corner.
    float    u0 = 0.0f, v0 = 0.0f, u1 = 1.0f, v1 = 1.0f;
    std::shared_ptr<TextureLease> lease;
};

class FilmstripRenderer {
public:
    FilmstripRenderer();
    ~FilmstripRenderer();

    FilmstripRenderer(const FilmstripRenderer&)            = delete;
    FilmstripRenderer& operator=(const FilmstripRenderer&) = delete;

    // Spawn the render thread and create a window-capable ES3 context that SHARES
    // objects with `egl_share_context` on `egl_display` (the Compositor's sink
    // group), so the thread can bind Filmstrip Cache textures. Returns false if
    // the context could not be created. Idempotent.
    bool start(void* egl_display, void* egl_share_context);

    // Stop the render thread, destroy the window surface + context. Idempotent.
    void stop();

    // Attach / swap / detach the host's Filmstrip Surface window (an
    // ANativeWindow*). nullptr detaches (surface destroyed); a new handle
    // attaches or swaps in place. Thread-safe; serviced on the render thread.
    void set_surface(void* window);

    // Ask the render thread to redraw (a new layout or a newly-filled thumbnail).
    // Thread-safe; coalesced.
    void invalidate();

    // Install the frame builder (the Compositor). Called on the render thread with
    // the GL context current: it maps the visible timeline range onto the surface
    // and fills `out` with the thumbnail quads to tile, and sets `anchor_out` to the
    // Filmstrip Anchor (timeline ns) it tiled around — the renderer reports that
    // through the present callback after the swap. Thread-safe to set.
    using FrameBuilder = std::function<void(
        int surf_w, int surf_h, std::vector<FilmstripQuad>& out, int64_t& anchor_out)>;
    void set_frame_builder(FrameBuilder builder);

    // Install the Anchor Presented callback: invoked on the render thread (no GL /
    // internal lock held) right after eglSwapBuffers, but only when the presented
    // Filmstrip Anchor CHANGES — so a re-anchor fires it once, not every continuous
    // redraw. Lets the host double-buffer bands flash-free (AVF-Demo ADR-0007).
    using PresentCallback = std::function<void(int64_t anchor_ns)>;
    void set_present_callback(PresentCallback cb);

    // While true the render thread redraws at a low cadence (so thumbnails that
    // the background sweep fills in while idle appear without a host nudge); while
    // false it only redraws on invalidate/attach. Set true when a visible range
    // exists, false when the Filmstrip is idle/empty. Thread-safe.
    void set_continuous(bool on);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
