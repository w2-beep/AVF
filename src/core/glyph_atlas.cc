// Glyph Atlas (ADR-0036, issue 0034). Memoizes per-glyph MSDFs and shelf-packs
// them into one fixed-width, growing-height float-RGB texture the platform Text
// Pass uploads once. v1: single font, MSDF (outline) glyphs only; LRU eviction
// and the colour-bitmap (emoji) path are later slices.
#include "avf/core/glyph_atlas.h"

#include <algorithm>
#include <cstddef>

#include "avf/core/glyph_msdf.h"

namespace avf {

GlyphAtlas::GlyphAtlas(const FontFace& face, int px_em, int pad, int atlas_width)
    : face_(&face), px_em_(px_em), pad_(pad), width_(atlas_width) {}

void GlyphAtlas::grow_height(int needed_h) {
    std::vector<float> next(static_cast<std::size_t>(width_) * needed_h * 3, 0.0f);
    std::copy(rgb_.begin(), rgb_.end(), next.begin());
    rgb_.swap(next);
    height_ = needed_h;
}

const GlyphAtlasEntry* GlyphAtlas::ensure(std::uint32_t glyph_id) {
    if (auto it = slots_.find(glyph_id); it != slots_.end()) {
        return it->second.has_outline ? &it->second.entry : nullptr;
    }

    std::optional<MsdfGlyph> msdf =
        generate_glyph_msdf(*face_, glyph_id, px_em_, pad_);
    if (!msdf.has_value()) {
        slots_.emplace(glyph_id, Slot{/*has_outline=*/false, {}});
        return nullptr;
    }

    const int gw = msdf->width;
    const int gh = msdf->height;

    // A 1-texel transparent gutter between packed cells. Without it, the Text
    // Pass's bilinear atlas sampling at a glyph quad's edge reads one texel into
    // the NEIGHBOURING glyph's cell, leaking spurious coverage as faint vertical
    // seams between glyphs (ADR-0036). The gutter columns/rows stay 0 (cleared by
    // grow_height) so an edge sample blends with transparency, not a neighbour.
    constexpr int kGutter = 1;

    // Shelf packing: advance along the current row, wrap to a new shelf when the
    // glyph would overflow the fixed atlas width.
    if (cursor_x_ + gw > width_) {
        shelf_y_ += shelf_h_;
        cursor_x_ = 0;
        shelf_h_  = 0;
    }
    const int x = cursor_x_;
    const int y = shelf_y_;
    cursor_x_ += gw + kGutter;
    shelf_h_ = std::max(shelf_h_, gh + kGutter);

    if (const int needed_h = shelf_y_ + shelf_h_; needed_h > height_) {
        grow_height(needed_h);
    }

    for (int row = 0; row < gh; ++row) {
        for (int col = 0; col < gw; ++col) {
            const std::size_t src =
                (static_cast<std::size_t>(row) * gw + col) * 3;
            const std::size_t dst =
                (static_cast<std::size_t>(y + row) * width_ + (x + col)) * 3;
            rgb_[dst + 0] = msdf->rgb[src + 0];
            rgb_[dst + 1] = msdf->rgb[src + 1];
            rgb_[dst + 2] = msdf->rgb[src + 2];
        }
    }

    GlyphAtlasEntry e;
    e.x        = x;
    e.y        = y;
    e.w        = gw;
    e.h        = gh;
    e.left     = msdf->left;
    e.top      = msdf->top;
    e.px_range = msdf->px_range;

    auto [it, _] = slots_.emplace(glyph_id, Slot{/*has_outline=*/true, e});
    return &it->second.entry;
}

}  // namespace avf
