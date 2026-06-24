// Glyph Atlas (ADR-0036, issue 0034; CONTEXT "Glyph Atlas").
//
// The cached texture a Text Pass draws from: keyed by glyph id, filled on
// demand (CJK cannot be pre-baked), each entry an MSDF — resolution-independent,
// so one entry serves every display size and outline/glow/shadow are cheap GPU
// threshold bands. Pure core, host-testable; the platform Text Pass uploads
// rgb() once and draws per-glyph quads using each entry's texel rect + metrics.
//
// v1 scope: a single font (no fallback yet) and MSDF (outline) glyphs only; the
// colour-bitmap (emoji) path and LRU eviction land in later slices.
#pragma once

#include <cstdint>
#include <unordered_map>
#include <vector>

#include "avf/core/text_shape.h"  // FontFace

namespace avf {

// One glyph's placement in the atlas. The texel rect (x,y,w,h, top-left origin,
// y-down) locates its MSDF in the atlas texture; left/top/px_range are the
// generation-size metrics (px) the Text Pass scales by display_size/px_em.
struct GlyphAtlasEntry {
    int   x = 0, y = 0, w = 0, h = 0;
    float left     = 0.0f;
    float top      = 0.0f;
    float px_range = 0.0f;
};

class GlyphAtlas {
public:
    // `face` must outlive the atlas. `px_em` is the fixed MSDF generation size
    // (entries serve every display size); `pad` is the per-glyph spread border.
    GlyphAtlas(const FontFace& face, int px_em, int pad, int atlas_width = 512);

    // Ensure `glyph_id` is present, generating + packing its MSDF on first use
    // and reusing it thereafter. Returns nullptr for a glyph with no outline
    // (e.g. a space). The returned pointer is stable for the atlas's lifetime.
    const GlyphAtlasEntry* ensure(std::uint32_t glyph_id);

    // The fixed MSDF generation size (px-per-em) every entry is rasterized at;
    // a consumer scales an entry's metrics by display_px / px_em.
    [[nodiscard]] int px_em() const noexcept { return px_em_; }
    [[nodiscard]] int width() const noexcept { return width_; }
    [[nodiscard]] int height() const noexcept { return height_; }
    [[nodiscard]] const std::vector<float>& rgb() const noexcept { return rgb_; }
    [[nodiscard]] std::size_t glyph_count() const noexcept { return slots_.size(); }

private:
    void grow_height(int needed_h);

    struct Slot {
        bool           has_outline = false;
        GlyphAtlasEntry entry{};
    };

    const FontFace* face_;
    int             px_em_;
    int             pad_;
    int             width_;
    int             height_ = 0;

    // shelf packer cursor
    int cursor_x_ = 0;
    int shelf_y_  = 0;
    int shelf_h_  = 0;

    std::vector<float>                       rgb_;  // width_*height_*3
    std::unordered_map<std::uint32_t, Slot>  slots_;
};

}  // namespace avf
