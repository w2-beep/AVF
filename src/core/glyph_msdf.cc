// Glyph MSDF generation (ADR-0036, issue 0034).
//
// Decompose the glyph's FreeType outline into an msdfgen::Shape, edge-colour
// it, and rasterize a multi-channel signed distance field with msdfgen-core.
// We feed msdfgen our OWN FreeType outline (no msdfgen-ext, no second
// FreeType), keeping a single font stack across host + Android.
#include "avf/core/glyph_msdf.h"

#include <cmath>
#include <cstddef>

#include "font_face_impl.h"

#include FT_OUTLINE_H

#include <msdfgen.h>

namespace avf {

namespace {

// FreeType scaled outline coords are 26.6 fixed point (1/64 px after
// FT_Set_Pixel_Sizes); convert to px doubles for msdfgen.
constexpr double kFt = 1.0 / 64.0;

msdfgen::Point2 pt(const FT_Vector* v) {
    return msdfgen::Point2(static_cast<double>(v->x) * kFt,
                           static_cast<double>(v->y) * kFt);
}

struct DecomposeCtx {
    msdfgen::Shape*   shape   = nullptr;
    msdfgen::Contour* contour = nullptr;
    msdfgen::Point2   pos{};
};

int move_to(const FT_Vector* to, void* user) {
    auto* c    = static_cast<DecomposeCtx*>(user);
    c->contour = &c->shape->addContour();
    c->pos     = pt(to);
    return 0;
}

int line_to(const FT_Vector* to, void* user) {
    auto*           c = static_cast<DecomposeCtx*>(user);
    msdfgen::Point2 e = pt(to);
    if (e != c->pos) {
        c->contour->addEdge(msdfgen::EdgeHolder(c->pos, e));
        c->pos = e;
    }
    return 0;
}

int conic_to(const FT_Vector* ctrl, const FT_Vector* to, void* user) {
    auto* c = static_cast<DecomposeCtx*>(user);
    c->contour->addEdge(msdfgen::EdgeHolder(c->pos, pt(ctrl), pt(to)));
    c->pos = pt(to);
    return 0;
}

int cubic_to(const FT_Vector* c1, const FT_Vector* c2, const FT_Vector* to,
             void* user) {
    auto* c = static_cast<DecomposeCtx*>(user);
    c->contour->addEdge(msdfgen::EdgeHolder(c->pos, pt(c1), pt(c2), pt(to)));
    c->pos = pt(to);
    return 0;
}

}  // namespace

std::optional<MsdfGlyph> generate_glyph_msdf(const FontFace& face,
                                             std::uint32_t   glyph_id,
                                             int px_em, int pad) {
    if (face.impl() == nullptr || face.impl()->ft_face == nullptr || px_em <= 0 ||
        pad < 0) {
        return std::nullopt;
    }
    FT_Face ft = face.impl()->ft_face;

    if (FT_Set_Pixel_Sizes(ft, 0, static_cast<FT_UInt>(px_em)) != 0) {
        return std::nullopt;
    }
    if (FT_Load_Glyph(ft, glyph_id, FT_LOAD_NO_BITMAP | FT_LOAD_NO_HINTING) != 0) {
        return std::nullopt;
    }
    if (ft->glyph->format != FT_GLYPH_FORMAT_OUTLINE ||
        ft->glyph->outline.n_points == 0) {
        return std::nullopt;  // no outline (e.g. a space)
    }

    msdfgen::Shape shape;
    DecomposeCtx   ctx;
    ctx.shape = &shape;

    FT_Outline_Funcs funcs{};
    funcs.move_to  = move_to;
    funcs.line_to  = line_to;
    funcs.conic_to = conic_to;
    funcs.cubic_to = cubic_to;
    if (FT_Outline_Decompose(&ft->glyph->outline, &funcs, &ctx) != 0) {
        return std::nullopt;
    }
    shape.normalize();
    msdfgen::edgeColoringSimple(shape, 3.0);

    const msdfgen::Shape::Bounds b = shape.getBounds();
    const int w = static_cast<int>(std::ceil(b.r - b.l)) + 2 * pad;
    const int h = static_cast<int>(std::ceil(b.t - b.b)) + 2 * pad;
    if (w <= 0 || h <= 0) return std::nullopt;

    const double           px_range = static_cast<double>(2 * pad);
    const msdfgen::Vector2 scale(1.0, 1.0);
    const msdfgen::Vector2 translate(-b.l + pad, -b.b + pad);

    msdfgen::Bitmap<float, 3> bmp(w, h);
    msdfgen::generateMSDF(bmp, shape, msdfgen::Range(px_range), scale, translate);

    const msdfgen::BitmapConstRef<float, 3> ref = bmp;

    MsdfGlyph out;
    out.width    = w;
    out.height   = h;
    out.px_range = static_cast<float>(px_range);
    out.rgb.resize(static_cast<std::size_t>(w) * h * 3);
    // msdfgen stores y-up (row 0 = bottom); emit top-left origin (y-down).
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float*      px = ref(x, h - 1 - y);
            const std::size_t o  = (static_cast<std::size_t>(y) * w + x) * 3;
            out.rgb[o + 0] = px[0];
            out.rgb[o + 1] = px[1];
            out.rgb[o + 2] = px[2];
        }
    }
    // Bitmap top-left relative to the baseline pen origin, y-down.
    out.left = static_cast<float>(b.l - pad);
    out.top  = static_cast<float>(-(b.t + pad));
    return out;
}

}  // namespace avf
