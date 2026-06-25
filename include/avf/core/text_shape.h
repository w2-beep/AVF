// Text shaping/layout — turn a run of text + a font into positioned glyphs
// (ADR-0036, CONTEXT.md "Text Pass" / "Glyph Atlas"). This is the host-testable
// core of the engine-side text stack: HarfBuzz shapes here; the platform Text
// Pass later rasterizes and draws the glyphs this produces.
//
// Pure core value logic, no GL and no platform deps. HarfBuzz handles are kept
// behind a pimpl so <hb.h> never leaks into avf's public headers.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace avf {

// Internal font handle storage (HarfBuzz + FreeType), defined in
// src/core/font_face_impl.h. Opaque to public callers.
struct FontFaceImpl;

// One shaped glyph positioned along a single line, in pixels relative to the
// line's start pen origin (y-down). `glyph_id` is the font's OWN glyph index
// (not a Unicode codepoint). `advance` is the horizontal pen advance HarfBuzz
// computed for this glyph at the requested size.
struct ShapedGlyph {
    std::uint32_t glyph_id = 0;
    float         pen_x    = 0.0f;
    float         pen_y    = 0.0f;
    float         advance  = 0.0f;
};

// The result of shaping ONE run of text in ONE font at ONE pixel size: the
// positioned glyphs plus the total advance width of the line.
struct ShapedLine {
    std::vector<ShapedGlyph> glyphs;
    float                    width = 0.0f;
};

// A loaded font face: owns the font bytes and the HarfBuzz face/font handles
// derived from them. Move-only (owns native handles). Construct from in-memory
// TTF/OTF bytes via `from_bytes` so core stays filesystem-free.
class FontFace {
public:
    // Load a face from in-memory TTF/OTF bytes. Returns nullopt if the bytes do
    // not form a usable font face. Takes ownership of `bytes`.
    static std::optional<FontFace> from_bytes(std::vector<unsigned char> bytes);

    FontFace(FontFace&&) noexcept;
    FontFace& operator=(FontFace&&) noexcept;
    ~FontFace();

    FontFace(const FontFace&)            = delete;
    FontFace& operator=(const FontFace&) = delete;

    // Internal accessor for core font routines (shaping, MSDF generation). The
    // returned type is opaque to public callers; core TUs include
    // font_face_impl.h to dereference it. Not part of the public contract.
    [[nodiscard]] const FontFaceImpl* impl() const noexcept { return impl_.get(); }

private:
    explicit FontFace(std::unique_ptr<FontFaceImpl> impl);
    std::unique_ptr<FontFaceImpl> impl_;
};

// Shape one run of left-to-right text in `face` at `px` pixels-per-em.
ShapedLine shape_run(const FontFace& face, std::string_view utf8, float px);

// Vertical line metrics for `face` at `px` pixels-per-em, in pixels. `ascent` is
// the (positive) distance from baseline to the line's top, `descent` the
// (positive) distance from baseline to the bottom, `line_gap` the font's extra
// leading. `line_height = ascent + descent + line_gap` is the natural distance
// between successive baselines; multi-line layout multiplies it by line spacing.
struct FontMetrics {
    float ascent      = 0.0f;
    float descent     = 0.0f;
    float line_gap    = 0.0f;
    float line_height = 0.0f;
};
FontMetrics font_metrics(const FontFace& face, float px);

}  // namespace avf
