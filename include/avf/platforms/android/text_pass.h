// Text Pass GL half (ADR-0036, CONTEXT.md "Text Pass"). Rasterizes a Text
// Clip's TextSpec into ONE RGBA texture: shape (HarfBuzz) → MSDF glyph atlas →
// CPU layout (all host-tested core) → upload the atlas once and draw per-glyph
// quads through an MSDF shader into a tightly-boxed output texture. That texture
// then flows through the ordinary Compositor Layout/opacity/composite path
// exactly like a decoded video frame — it is NOT first-class on the timeline.
//
// The picture is premultiplied-alpha (glyph coverage in A), so the composite can
// blend it OVER lower tracks; the area between glyphs is transparent.
//
// Caching: render() is keyed by (content, fill, display size, canvas) so a
// static Text Clip rasterizes ONCE and every later frame is a map lookup. GL
// objects (program, atlas texture, output textures, FBO) are owned here and
// freed in teardown(); the owning Compositor must call render()/teardown() with
// a GL context current that SHARES with the display sink (so the output texture
// is sampleable by the composite FBO and the sink without a copy).
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <GLES3/gl3.h>

#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "avf/api/editor.h"  // TextSpec
#include "avf/core/clock_time.h"
#include "avf/core/glyph_atlas.h"
#include "avf/core/text_anim.h"   // TextAnim
#include "avf/core/text_shape.h"  // FontFace
#include "avf/platforms/android/video_track_source.h"  // CachedFrame

namespace avf {
namespace android {

class TextPass {
public:
    TextPass() = default;
    ~TextPass();

    TextPass(const TextPass&)            = delete;
    TextPass& operator=(const TextPass&) = delete;

    // Rasterize `spec` (+ optional per-glyph `anim`) into a text-box-sized RGBA
    // (premultiplied) texture. `canvas_w/h` is the Project Resolution
    // (TextSpec::size is a fraction of canvas height). `font_bytes` is the
    // default font (built into a FontFace lazily, once). Requires a shared GL
    // context current. Returns a CachedFrame whose `.texture` is owned by this
    // TextPass (kept alive in its cache); `.texture == 0` on empty text, no
    // font, or any GL/shape failure. The returned CachedFrame's `base_rect_*`
    // marks the static-text sub-rect inside the texture (ADR-0038); for an
    // empty `anim` the rect equals the full texture (cache fast path
    // unchanged). When `anim` is non-empty the Text Pass evaluates per-glyph
    // animation at `clip_relative_t`, grows the texture by `compute_anim_extents`
    // on each side and skips its content cache (per-frame re-render).
    // `render_scale` (>=1) supersamples the raster to the clip's on-screen
    // Layout transform scale (ADR-0034). The composite magnifies the text
    // texture by the clip's scale, so a fixed-em texture goes soft once scaled
    // up; rasterising the em (and wrap width) at `render_scale` keeps strokes
    // crisp because the aspect — hence the aspect-fit placement — is unchanged,
    // only the texel density grows. Default 1.0 == legacy behaviour.
    CachedFrame render(const TextSpec& spec, const TextAnim& anim,
                       ClockTime clip_relative_t, int canvas_w, int canvas_h,
                       const std::vector<unsigned char>& font_bytes,
                       float render_scale = 1.0f);

    // Pre-warm the one-time, content-independent costs so the user's FIRST typed
    // character does not pay them on the render thread: parse `font_bytes` into a
    // FontFace (HarfBuzz + FreeType, ~10ms for a CJK font) and compile the glyph
    // + background GL programs (driver shader compile). The Compositor calls this
    // at cold open (ADR-0036), where the work hides behind the rebuild that is
    // already in flight. Idempotent (each ensure_* no-ops once done). Requires a
    // shared GL context current. Returns false if the font/programs failed.
    bool prewarm(const std::vector<unsigned char>& font_bytes);

    // Free every GL object. Call with the shared context current (Compositor
    // teardown), before the context is destroyed.
    void teardown() noexcept;

private:
    struct Entry {
        GLuint tex = 0;
        int    w   = 0;
        int    h   = 0;
        // The tight glyph box (decoration-independent) within the texture, in
        // texture px: {x,y} = top-left offset (the ink insets), {w,h} = the glyph
        // box. The Compositor fits THIS sub-rect into the clip dst so the 字号 is
        // set by the outline/shadow-independent glyph box and decorations spill
        // outside dst — adjusting outline never resizes/jitters the letter. 0 ⇒
        // fall back to the whole texture (as_frame).
        float  base_x = 0.0f, base_y = 0.0f, base_w = 0.0f, base_h = 0.0f;
        // Position of this entry's key in lru_ (front = most-recently used). Lets
        // a cache hit splice to front in O(1) and bounds the texture pool below.
        std::list<std::string>::iterator lru_it{};
    };

    bool ensure_program() noexcept;
    bool ensure_bg_program() noexcept;
    bool ensure_font(const std::vector<unsigned char>& font_bytes);
    void upload_atlas() noexcept;
    CachedFrame as_frame(const Entry& e) const;

    // Lazily-built font + its glyph atlas (single default font, v1).
    std::optional<FontFace>     face_;
    std::unique_ptr<GlyphAtlas> atlas_;
    int  atlas_glyphs_uploaded_ = -1;  // glyph_count() last uploaded; -1 = never

    // Glyph program: MSDF fill + outline band + (in the shadow pass) a softened
    // single-colour copy of the outlined silhouette (ADR-0037). `a_alpha`
    // carries per-vertex (== per-glyph after broadcast) opacity for TextAnim's
    // per-glyph fade (issue 0038); static text just feeds it 1.0.
    GLuint program_    = 0;
    GLint  a_pos_      = -1;
    GLint  a_uv_       = -1;
    GLint  a_alpha_    = -1;
    GLint  a_block_    = -1;  // static-layout px (pre-anim), for Gradient Fill
    GLint  u_atlas_    = -1;
    GLint  u_fill_     = -1;
    GLint  u_outline_  = -1;
    GLint  u_outlineT_ = -1;  // outline half-width in MSDF (median) units
    GLint  u_soft_     = -1;  // extra edge softness in median units (shadow)
    GLint  u_shadow_   = -1;  // 1 = shadow pass (single colour), 0 = fill+outline
    // Gradient Fill (CONTEXT "Gradient Fill"): replaces the constant fill colour
    // with a whole-block linear gradient sampled at the static block position.
    GLint  u_gradN_    = -1;  // active stop count; 0 = solid fill (no gradient)
    GLint  u_gradAxis_ = -1;  // vec4(dir.xy, origin, length) from resolve_gradient_axis
    GLint  u_gradPos_  = -1;  // float[8] stop positions (sorted ascending)
    GLint  u_gradCol_  = -1;  // vec4[8] stop colours (straight RGBA)

    // Background program: an anti-aliased rounded rectangle behind the block.
    GLuint bg_program_   = 0;
    GLint  bg_a_pos_     = -1;
    GLint  bg_a_local_   = -1;  // px from the rect centre
    GLint  bg_u_color_   = -1;
    GLint  bg_u_half_    = -1;  // half extents (px)
    GLint  bg_u_radius_  = -1;  // corner radius (px)
    GLuint bg_vbo_       = 0;

    GLuint vbo_       = 0;
    GLuint fbo_       = 0;
    GLuint atlas_tex_ = 0;

    // 外发光 offscreen pre-pass (ADR-0039): the outline silhouette is rendered to
    // a scratch texture, separable-gaussian blurred (ping-pong a<->b), then
    // colourised and composited UNDER the text. One program does both the blur
    // taps and the colourise-compose (u_taps=0 + colour multiply). Fullscreen
    // triangle, no vertex buffer (gl_VertexID). Scratch textures are reallocated
    // when the output size changes, like anim_tex_.
    bool ensure_glow_program() noexcept;

    // Render the glow bloom and composite it into `target_tex`, UNDER the text
    // (above the drop shadow, below outline+fill — ADR-0039 layer order). Owns
    // the whole pre-pass: (re)allocates the ping-pong scratch textures for
    // `total_w`×`total_h`, draws the outlined silhouette via `draw_silhouette`
    // (the caller's glyph-draw closure, run in single-colour mode), separable-
    // gaussian blurs it by `glow_px`, and composites it colourised by the
    // premultiplied `cr,cg,cb,ca`. Leaves the glyph program bound with the atlas
    // on unit 0 so the caller's fill pass continues unchanged; GL blend is left
    // as the premultiplied-OVER state the fill pass expects.
    void composite_glow_prepass(
        GLuint target_tex, int total_w, int total_h, float glow_px,
        bool has_outline, float outlineT, float cr, float cg, float cb, float ca,
        const std::function<void()>& draw_silhouette) noexcept;

    GLuint glow_program_  = 0;
    GLint  glow_u_src_    = -1;
    GLint  glow_u_step_   = -1;  // per-tap uv offset (0,0 for the compose pass)
    GLint  glow_u_taps_   = -1;  // taps per side (0 = sample centre only)
    GLint  glow_u_sigma_  = -1;  // gaussian sigma in tap units
    GLint  glow_u_color_  = -1;  // premultiplied colourise (white for blur passes)
    GLuint glow_tex_a_    = 0;
    GLuint glow_tex_b_    = 0;
    int    glow_tex_w_    = 0;
    int    glow_tex_h_    = 0;

    // content/size/canvas → rendered output texture (static text renders once).
    // Bounded LRU pool of rendered text textures (keyed by content+style+size).
    // UNBOUNDED growth here was a GL-texture leak: live restyling (e.g. dragging
    // the colour/HSV picker) mints a new key — hence a new ~MBs RGBA texture —
    // every frame, exhausting GPU/native memory in seconds (SIGBUS/OOM). The cap
    // bounds the pool; a miss just re-renders (single-digit ms). Eviction is safe:
    // the lease doesn't own the GL texture and the Compositor only references the
    // most-recent render, so the oldest entry is never in flight.
    std::unordered_map<std::string, Entry> cache_;
    std::list<std::string>                 lru_;  // front = MRU, back = evict next
    static constexpr std::size_t           kMaxCacheEntries = 16;

    // Single-slot scratch texture for the per-glyph-animation path (issue 0038,
    // ADR-0038). Each animated `render()` reallocates this slot (the previous
    // frame's anim texture has been consumed by the synchronous Compositor
    // synthesis by the time we re-enter), so a non-cached, ever-fresh texture
    // for every animated grid_t needs no ring buffer. `teardown()` frees it.
    GLuint anim_tex_   = 0;
    int    anim_tex_w_ = 0;
    int    anim_tex_h_ = 0;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
