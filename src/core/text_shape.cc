// Core text shaping/layout via HarfBuzz (ADR-0036, issue 0034).
//
// HarfBuzz shapes straight from the font blob using its built-in OpenType
// engine (hb-ot) — no FreeType integration in HarfBuzz (see thirdparty/text).
// FontFace also opens a FreeType face from the same bytes for glyph outlines /
// MSDF (used by glyph_msdf.cc). Glyph positions are emitted in pixels:
// HarfBuzz works in integer "scaled units", so we set the font scale to px*64
// and divide outputs by 64, giving 1/64-px precision in the float positions.
#include "avf/core/text_shape.h"

#include <cmath>
#include <utility>

#include "font_face_impl.h"

namespace avf {

namespace {
constexpr double kHbScale = 64.0;  // 26.6-style fixed point for sub-pixel positions
}

FontFace::FontFace(std::unique_ptr<FontFaceImpl> impl) : impl_(std::move(impl)) {}
FontFace::FontFace(FontFace&&) noexcept            = default;
FontFace& FontFace::operator=(FontFace&&) noexcept = default;
FontFace::~FontFace()                              = default;

std::optional<FontFace> FontFace::from_bytes(std::vector<unsigned char> bytes) {
    if (bytes.empty()) return std::nullopt;

    auto impl   = std::make_unique<FontFaceImpl>();
    impl->bytes = std::move(bytes);

    // HarfBuzz: READONLY blob references impl->bytes, which outlive it.
    impl->blob = hb_blob_create(reinterpret_cast<const char*>(impl->bytes.data()),
                                static_cast<unsigned>(impl->bytes.size()),
                                HB_MEMORY_MODE_READONLY, nullptr, nullptr);
    if (hb_blob_get_length(impl->blob) == 0) return std::nullopt;

    impl->face = hb_face_create(impl->blob, /*index=*/0);
    if (hb_face_get_glyph_count(impl->face) == 0) return std::nullopt;

    impl->font = hb_font_create(impl->face);

    // FreeType: a face over the same in-memory bytes for glyph outlines / MSDF.
    if (FT_Init_FreeType(&impl->ft_lib) != 0) return std::nullopt;
    if (FT_New_Memory_Face(impl->ft_lib, impl->bytes.data(),
                           static_cast<FT_Long>(impl->bytes.size()), 0,
                           &impl->ft_face) != 0) {
        return std::nullopt;
    }

    return FontFace(std::move(impl));
}

ShapedLine shape_run(const FontFace& face, std::string_view utf8, float px) {
    ShapedLine out;
    hb_font_t* font = face.impl()->font;

    const int scale = static_cast<int>(std::lround(px * kHbScale));
    hb_font_set_scale(font, scale, scale);

    hb_buffer_t* buf = hb_buffer_create();
    hb_buffer_add_utf8(buf, utf8.data(), static_cast<int>(utf8.size()), 0,
                       static_cast<int>(utf8.size()));
    // Infer direction / script / language from the content (LTR Latin here).
    hb_buffer_guess_segment_properties(buf);

    hb_shape(font, buf, nullptr, 0);

    const unsigned             n    = hb_buffer_get_length(buf);
    const hb_glyph_info_t*     info = hb_buffer_get_glyph_infos(buf, nullptr);
    const hb_glyph_position_t* pos  = hb_buffer_get_glyph_positions(buf, nullptr);

    out.glyphs.reserve(n);
    float pen_x = 0.0f;
    float pen_y = 0.0f;
    for (unsigned i = 0; i < n; ++i) {
        ShapedGlyph g;
        g.glyph_id = info[i].codepoint;  // post-shaping, codepoint holds the glyph id
        g.pen_x    = pen_x + static_cast<float>(pos[i].x_offset / kHbScale);
        g.pen_y    = pen_y + static_cast<float>(pos[i].y_offset / kHbScale);
        g.advance  = static_cast<float>(pos[i].x_advance / kHbScale);
        out.glyphs.push_back(g);
        pen_x += static_cast<float>(pos[i].x_advance / kHbScale);
        pen_y += static_cast<float>(pos[i].y_advance / kHbScale);
    }
    out.width = pen_x;

    hb_buffer_destroy(buf);
    return out;
}

FontMetrics font_metrics(const FontFace& face, float px) {
    FontMetrics m;
    hb_font_t* font = face.impl()->font;

    const int scale = static_cast<int>(std::lround(px * kHbScale));
    hb_font_set_scale(font, scale, scale);

    hb_font_extents_t ext{};
    if (hb_font_get_h_extents(font, &ext)) {
        // HarfBuzz: ascender > 0 (up), descender < 0 (down), line_gap >= 0.
        m.ascent   = static_cast<float>(ext.ascender / kHbScale);
        m.descent  = static_cast<float>(-ext.descender / kHbScale);
        m.line_gap = static_cast<float>(ext.line_gap / kHbScale);
    }
    m.line_height = m.ascent + m.descent + m.line_gap;
    return m;
}

}  // namespace avf
