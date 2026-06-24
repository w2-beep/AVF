// Internal font handle storage shared by the core text TUs (shaping + MSDF).
// NOT a public header — it pulls in <hb.h> and FreeType, which we keep out of
// avf's public API. Lives under src/core, included only by text_shape.cc and
// glyph_msdf.cc.
#pragma once

#include <vector>

#include <hb.h>

#include <ft2build.h>
#include FT_FREETYPE_H

namespace avf {

// One loaded font face, owning the font bytes plus the HarfBuzz handles (for
// shaping) and the FreeType handles (for glyph outlines / MSDF). The bytes
// outlive both libraries' references to them (same struct).
struct FontFaceImpl {
    std::vector<unsigned char> bytes;

    hb_blob_t* blob = nullptr;
    hb_face_t* face = nullptr;
    hb_font_t* font = nullptr;

    FT_Library ft_lib  = nullptr;
    FT_Face    ft_face = nullptr;

    ~FontFaceImpl() {
        if (font) hb_font_destroy(font);
        if (face) hb_face_destroy(face);
        if (blob) hb_blob_destroy(blob);
        if (ft_face) FT_Done_Face(ft_face);
        if (ft_lib) FT_Done_FreeType(ft_lib);
    }
};

}  // namespace avf
