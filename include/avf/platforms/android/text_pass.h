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
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "avf/api/editor.h"  // TextSpec
#include "avf/core/glyph_atlas.h"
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

    // Rasterize `spec` into a text-box-sized RGBA (premultiplied) texture.
    // `canvas_w/h` is the Project Resolution (TextSpec::size is a fraction of
    // canvas height). `font_bytes` is the default font (built into a FontFace
    // lazily, once). Requires a shared GL context current. Returns a CachedFrame
    // whose `.texture` is owned by this TextPass (kept alive in its cache);
    // `.texture == 0` on empty text, no font, or any GL/shape failure.
    CachedFrame render(const TextSpec& spec, int canvas_w, int canvas_h,
                       const std::vector<unsigned char>& font_bytes);

    // Free every GL object. Call with the shared context current (Compositor
    // teardown), before the context is destroyed.
    void teardown() noexcept;

private:
    struct Entry {
        GLuint tex = 0;
        int    w   = 0;
        int    h   = 0;
    };

    bool ensure_program() noexcept;
    bool ensure_font(const std::vector<unsigned char>& font_bytes);
    void upload_atlas() noexcept;
    CachedFrame as_frame(const Entry& e) const;

    // Lazily-built font + its glyph atlas (single default font, v1).
    std::optional<FontFace>     face_;
    std::unique_ptr<GlyphAtlas> atlas_;
    int  atlas_glyphs_uploaded_ = -1;  // glyph_count() last uploaded; -1 = never

    // GL objects (created in the shared context on first render()).
    GLuint program_   = 0;
    GLint  a_pos_     = -1;
    GLint  a_uv_      = -1;
    GLint  u_atlas_   = -1;
    GLint  u_fill_    = -1;
    GLuint vbo_       = 0;
    GLuint fbo_       = 0;
    GLuint atlas_tex_ = 0;

    // content/size/canvas → rendered output texture (static text renders once).
    std::unordered_map<std::string, Entry> cache_;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
