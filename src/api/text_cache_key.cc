#include "avf/api/text_cache_key.h"

#include <cstdio>

namespace avf {

std::string text_cache_key(const TextSpec& spec, int canvas_w, int canvas_h,
                           const GradientFill& gfill, bool glow_active,
                           float render_scale) {
    // TextSpec::size is a fraction of canvas height; the display em (px) is what
    // actually drives rasterisation, so the key carries it (not the fraction).
    // `render_scale` (>=1) supersamples the raster to the clip's on-screen scale,
    // so the keyed em is the ENLARGED em — render_scale==1 reproduces the legacy
    // key byte-for-byte.
    const float display_px = spec.size * static_cast<float>(canvas_h) * render_scale;

    char buf[256];
    std::snprintf(
        buf, sizeof(buf),
        "|%.3f|%dx%d|f%u|o%u:%.4f|s%d:%.4f,%.4f,%.4f:%u|b%d:%u:%.4f,%.4f|a%d:%.4f,%.4f,%.4f",
        display_px, canvas_w, canvas_h, spec.fill_rgba, spec.outline.rgba,
        spec.outline.width, spec.shadow.enabled ? 1 : 0, spec.shadow.dx,
        spec.shadow.dy, spec.shadow.softness, spec.shadow.rgba,
        spec.background.enabled ? 1 : 0, spec.background.rgba,
        spec.background.radius, spec.background.padding,
        static_cast<int>(spec.align), spec.letter_spacing, spec.line_spacing,
        spec.wrap_width);
    std::string key = spec.content + buf;

    // Gradient Fill: keyed from the NORMALISED stops (sorted/clamped), so two
    // specs that render the same gradient share a key regardless of authored
    // stop order. Solid fill (inactive) appends nothing, keeping legacy keys
    // byte-identical (no churn).
    if (gfill.active) {
        char gbuf[48];
        std::snprintf(gbuf, sizeof(gbuf), "|g%.2f:%d", spec.gradient.angle_deg,
                      gfill.count);
        key += gbuf;
        for (int i = 0; i < gfill.count; ++i) {
            char sbuf[48];
            std::snprintf(sbuf, sizeof(sbuf), ":%.4f,%.4f,%.4f,%.4f,%.4f",
                          gfill.position[i], gfill.color[i * 4 + 0],
                          gfill.color[i * 4 + 1], gfill.color[i * 4 + 2],
                          gfill.color[i * 4 + 3]);
            key += sbuf;
        }
    }

    // 外发光 participates only when active (matching the pre-pass predicate), so
    // non-glow text keeps a byte-identical key.
    if (glow_active) {
        char gwbuf[48];
        std::snprintf(gwbuf, sizeof(gwbuf), "|gw%u:%.4f:%.4f", spec.glow.rgba,
                      spec.glow.radius, spec.glow.intensity);
        key += gwbuf;
    }
    return key;
}

}  // namespace avf
