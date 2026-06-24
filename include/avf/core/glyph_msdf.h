// Glyph MSDF generation — rasterize one glyph's vector outline into a
// multi-channel signed distance field (ADR-0036, issue 0034). Resolution-
// independent: generated once per (font, glyph) and reused at any display
// size, with outline/glow/shadow as cheap GPU threshold bands. Pure core,
// host-testable; the platform Text Pass uploads these into the Glyph Atlas.
#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "avf/core/text_shape.h"  // FontFace

namespace avf {

// A glyph's MSDF plus the metrics needed to place its quad. `rgb` is
// width*height*3 floats, row-major, channel-interleaved (top-left origin,
// y-down). The MEDIAN of the three channels at a texel reconstructs the signed
// distance: median > 0.5 is inside the glyph.
struct MsdfGlyph {
    int                width = 0;
    int                height = 0;
    std::vector<float> rgb;  // width*height*3

    // Top-left of the bitmap relative to the pen origin on the baseline, in px
    // at the generation size (y-down); lets the Text Pass place the quad.
    float left     = 0.0f;
    float top      = 0.0f;
    float px_range = 0.0f;  // SDF spread in px, for the sampling shader
};

// Generate an MSDF for `glyph_id` in `face` at `px_em` pixels-per-em, padded by
// `pad` px on each side (room for the distance spread + outline/glow). Returns
// nullopt for a glyph with no outline (e.g. a space) or on failure.
std::optional<MsdfGlyph> generate_glyph_msdf(const FontFace& face,
                                             std::uint32_t   glyph_id,
                                             int px_em, int pad);

}  // namespace avf
