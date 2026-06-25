// Text Pass GL half (ADR-0036). See text_pass.h.
#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include "avf/platforms/android/text_pass.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "avf/core/logger.h"
#include "avf/core/text_anim.h"
#include "avf/core/text_layout.h"
#include "avf/platforms/android/gl_util.h"  // gl_build_program

namespace avf {
namespace android {

namespace {
constexpr const char* TAG = "TextPass";

// Fixed MSDF generation size + spread border for the shared glyph atlas. MSDF is
// resolution-independent, so one atlas serves every display size; these only
// trade atlas memory vs. edge-band headroom. The pad also caps how far outline /
// shadow bands can reach (ADR-0037).
constexpr int kAtlasPxEm = 48;
constexpr int kAtlasPad  = 6;

// Per-vertex alpha rides alongside pos/uv so per-glyph TextAnim opacity (issue
// 0038) attenuates the MSDF coverage on the way out. Static text just sets
// every vertex's alpha to 1.0 so the static path is bit-identical to before.
constexpr const char* kTextVertexShader = R"(#version 300 es
in vec2 a_pos;
in vec2 a_uv;
in float a_alpha;
out vec2 v_uv;
out float v_alpha;
void main() {
    gl_Position = vec4(a_pos, 0.0, 1.0);
    v_uv = a_uv;
    v_alpha = a_alpha;
}
)";

// MSDF reconstruction with in-shader style bands (ADR-0037). The median of the 3
// channels is the signed distance (>0 inside the glyph); fwidth gives a
// screen-space anti-aliased edge, resolution-independent. Two passes share this
// shader:
//   - fill pass (u_shadow=0): outline OVER, fill OVER outline, one premultiplied
//     output colour. The outline band reaches u_outlineT (median units) outside
//     the edge.
//   - shadow pass (u_shadow=1): a single-colour (u_outline) softened copy of the
//     OUTLINED silhouette, drawn translated behind the fill pass.
// Output is PREMULTIPLIED; glyph quads compose with ordinary OVER
// (glBlendFunc(ONE, 1-SRC_ALPHA)). The atlas gutter — not GL_MAX — is what keeps
// overlapping quads seam-free (ADR-0037), so multi-colour layers are safe.
constexpr const char* kTextFragShader = R"(#version 300 es
precision highp float;
in  vec2 v_uv;
in  float v_alpha;
out vec4 o;
uniform sampler2D u_atlas;
uniform vec4      u_fill;      // straight RGBA
uniform vec4      u_outline;   // straight RGBA (a=0 => no outline)
uniform float     u_outlineT;  // outline half-width, median units
uniform float     u_soft;      // extra softness, median units (shadow)
uniform int       u_shadow;    // 1 = shadow pass
float md(vec3 m) { return max(min(m.r, m.g), min(max(m.r, m.g), m.b)); }
void main() {
    float d  = md(texture(u_atlas, v_uv).rgb) - 0.5;
    float aa = fwidth(d) + u_soft;
    if (u_shadow == 1) {
        float cov = smoothstep(-aa, aa, d + u_outlineT);
        float a   = u_outline.a * cov;
        o = vec4(u_outline.rgb * a, a);
        // Per-glyph anim opacity attenuates the already-premultiplied output
        // (issue 0038): scale RGB and A together so the result stays
        // premultiplied for the OVER blend that composes the glyph quad.
        o *= v_alpha;
        return;
    }
    float covO = smoothstep(-aa, aa, d + u_outlineT);
    float covF = smoothstep(-aa, aa, d);
    float oa = u_outline.a * covO;
    vec3  oc = u_outline.rgb * oa;
    float fa = u_fill.a * covF;
    vec3  fc = u_fill.rgb * fa;
    // fill OVER outline (both premultiplied).
    o.rgb = fc + oc * (1.0 - fa);
    o.a   = fa + oa * (1.0 - fa);
    o *= v_alpha;
}
)";

constexpr const char* kBgVertexShader = R"(#version 300 es
in vec2 a_pos;
in vec2 a_local;
out vec2 v_local;
void main() {
    gl_Position = vec4(a_pos, 0.0, 1.0);
    v_local = a_local;
}
)";

// Anti-aliased rounded rectangle (signed-distance), premultiplied output.
constexpr const char* kBgFragShader = R"(#version 300 es
precision highp float;
in  vec2 v_local;
out vec4 o;
uniform vec4  u_color;   // straight RGBA
uniform vec2  u_half;    // half extents (px)
uniform float u_radius;  // corner radius (px)
void main() {
    vec2  q  = abs(v_local) - u_half + u_radius;
    float sd = min(max(q.x, q.y), 0.0) + length(max(q, vec2(0.0))) - u_radius;
    float aa = fwidth(sd);
    float cov = 1.0 - smoothstep(-aa, aa, sd);
    float a = u_color.a * cov;
    o = vec4(u_color.rgb * a, a);
}
)";

avf::TextAlign to_core_align(avf::TextSpec::Align a) {
    switch (a) {
        case avf::TextSpec::Align::Center: return avf::TextAlign::Center;
        case avf::TextSpec::Align::Right:  return avf::TextAlign::Right;
        case avf::TextSpec::Align::Left:
        default:                           return avf::TextAlign::Left;
    }
}

struct Rgba {
    float r, g, b, a;
};
Rgba unpack_rgba(std::uint32_t c) {
    return {((c >> 24) & 0xFFu) / 255.0f, ((c >> 16) & 0xFFu) / 255.0f,
            ((c >> 8) & 0xFFu) / 255.0f, (c & 0xFFu) / 255.0f};
}
}  // namespace

TextPass::~TextPass() {
    // GL objects must be freed with the context current (teardown()); the
    // destructor only drops CPU state if teardown() was already called.
}

bool TextPass::ensure_program() noexcept {
    if (program_) return true;
    program_ = gl_build_program(kTextVertexShader, kTextFragShader);
    if (!program_) {
        AVF_ERROR(TAG, "text program build failed");
        return false;
    }
    a_pos_      = glGetAttribLocation(program_, "a_pos");
    a_uv_       = glGetAttribLocation(program_, "a_uv");
    a_alpha_    = glGetAttribLocation(program_, "a_alpha");
    u_atlas_    = glGetUniformLocation(program_, "u_atlas");
    u_fill_     = glGetUniformLocation(program_, "u_fill");
    u_outline_  = glGetUniformLocation(program_, "u_outline");
    u_outlineT_ = glGetUniformLocation(program_, "u_outlineT");
    u_soft_     = glGetUniformLocation(program_, "u_soft");
    u_shadow_   = glGetUniformLocation(program_, "u_shadow");
    glGenBuffers(1, &vbo_);
    glGenFramebuffers(1, &fbo_);
    return true;
}

bool TextPass::ensure_bg_program() noexcept {
    if (bg_program_) return true;
    bg_program_ = gl_build_program(kBgVertexShader, kBgFragShader);
    if (!bg_program_) {
        AVF_ERROR(TAG, "text background program build failed");
        return false;
    }
    bg_a_pos_    = glGetAttribLocation(bg_program_, "a_pos");
    bg_a_local_  = glGetAttribLocation(bg_program_, "a_local");
    bg_u_color_  = glGetUniformLocation(bg_program_, "u_color");
    bg_u_half_   = glGetUniformLocation(bg_program_, "u_half");
    bg_u_radius_ = glGetUniformLocation(bg_program_, "u_radius");
    glGenBuffers(1, &bg_vbo_);
    return true;
}

bool TextPass::ensure_font(const std::vector<unsigned char>& font_bytes) {
    if (face_) return true;
    if (font_bytes.empty()) return false;
    auto f = FontFace::from_bytes(font_bytes);  // copies bytes into the face
    if (!f) {
        AVF_ERROR(TAG, "default font bytes are not a usable face");
        return false;
    }
    face_.emplace(std::move(*f));
    atlas_ = std::make_unique<GlyphAtlas>(*face_, kAtlasPxEm, kAtlasPad);
    return true;
}

void TextPass::upload_atlas() noexcept {
    const int aw = atlas_->width();
    const int ah = atlas_->height();
    if (aw <= 0 || ah <= 0) return;
    // Re-upload only when glyphs were added since the last upload.
    const int n = static_cast<int>(atlas_->glyph_count());
    if (atlas_tex_ && n == atlas_glyphs_uploaded_) return;

    const std::vector<float>& rgb = atlas_->rgb();  // aw*ah*3 in [0,1]
    std::vector<unsigned char> bytes(static_cast<size_t>(aw) * ah * 3);
    for (size_t i = 0; i < bytes.size() && i < rgb.size(); ++i) {
        float v = rgb[i];
        v = std::clamp(v, 0.0f, 1.0f);
        bytes[i] = static_cast<unsigned char>(v * 255.0f + 0.5f);
    }
    if (!atlas_tex_) glGenTextures(1, &atlas_tex_);
    glBindTexture(GL_TEXTURE_2D, atlas_tex_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, aw, ah, 0, GL_RGB, GL_UNSIGNED_BYTE,
                 bytes.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    atlas_glyphs_uploaded_ = n;
}

CachedFrame TextPass::as_frame(const Entry& e) const {
    CachedFrame f;
    f.texture = e.tex;
    f.width   = e.w;
    f.height  = e.h;
    f.black   = false;
    // The texture is owned by this TextPass's cache (alive for the Compositor's
    // lifetime); the lease only carries the handle so downstream copies behave
    // like a normal CachedFrame. Its deleter frees the lease struct, not the GL
    // texture (teardown() owns that), matching VideoTrackSource's contract.
    f.texture_lease = std::make_shared<TextureLease>(e.tex, 0);
    // Static-text cache path (ADR-0038): no anim margin, base_rect equals the
    // full texture so the Compositor's existing fit-to-texture behaviour stays
    // bit-identical.
    f.base_rect_x = 0.0f;
    f.base_rect_y = 0.0f;
    f.base_rect_w = static_cast<float>(e.w);
    f.base_rect_h = static_cast<float>(e.h);
    return f;
}

CachedFrame TextPass::render(const TextSpec& spec, const TextAnim& anim,
                             ClockTime clip_relative_t,
                             int canvas_w, int canvas_h,
                             const std::vector<unsigned char>& font_bytes) {
    CachedFrame empty;
    if (spec.content.empty() || canvas_w <= 0 || canvas_h <= 0) return empty;

    const float display_px = spec.size * static_cast<float>(canvas_h);
    if (display_px <= 0.0f) return empty;
    const float em = display_px;

    // ADR-0036 §8 static-cache fast path requires an EMPTY TextAnim: the
    // moment any curve is non-empty, every grid_t evaluates a different
    // per-glyph state, so the cache would store stale results. Empty anim ⇒
    // identical to the pre-issue-0038 path (bit-for-bit cache key, identity
    // GlyphAnim implicitly via nullptr xforms below).
    const bool has_anim = !(anim.opacity.empty() && anim.scale.empty() &&
                            anim.translate_x.empty() &&
                            anim.translate_y.empty() && anim.rotation.empty());

    // Cache key: identical text + style + size/canvas reuses its texture.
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
    const std::string key = spec.content + buf;
    if (!has_anim) {
        if (auto it = cache_.find(key); it != cache_.end()) {
            return as_frame(it->second);
        }
    }

    if (!ensure_font(font_bytes)) return empty;
    if (!ensure_program())        return empty;
    if (!ensure_bg_program())     return empty;

    TextBlockOpts opts;
    opts.align            = to_core_align(spec.align);
    opts.letter_spacing_em = spec.letter_spacing;
    opts.line_spacing     = spec.line_spacing;
    opts.wrap_width_px =
        spec.wrap_width > 0.0f ? spec.wrap_width * static_cast<float>(canvas_w)
                               : 0.0f;

    const TextLayout tight =
        layout_text_block(*face_, *atlas_, spec.content, display_px, opts);
    if (tight.quads.empty() || tight.out_width <= 0 || tight.out_height <= 0) {
        return empty;
    }

    // Resolve every em→px→median style magnitude in host-tested core (ADR-0037);
    // this layer only binds the results. `tight.px_range` is the MSDF spread in
    // output px the shader thresholds are measured in.
    TextStyleEm em_style;
    em_style.outline_width    = spec.outline.width;
    em_style.shadow_on        = spec.shadow.enabled;
    em_style.shadow_dx        = spec.shadow.dx;
    em_style.shadow_dy        = spec.shadow.dy;
    em_style.shadow_softness  = spec.shadow.softness;
    em_style.background_on     = spec.background.enabled;
    em_style.background_pad    = spec.background.padding;
    em_style.background_radius = spec.background.radius;
    const ResolvedTextStyle rs = resolve_text_style(
        em_style, em, tight.px_range, tight.out_width, tight.out_height);

    // Shift the glyph quads into the ink-expanded box reserved for the bands.
    const TextLayout lay = expand_to_ink_bounds(tight, rs.insets);

    upload_atlas();  // atlas now holds every glyph this block needs

    // ADR-0038: the Text Pass output texture is base_rect (= the ink-expanded
    // static box, rs.out_width × rs.out_height) plus a per-side AnimInsets
    // margin so per-glyph TextAnim can spill outside without clipping at the
    // texture edge. Static text (empty TextAnim) ⇒ zero margin ⇒ texture ==
    // base_rect, every existing pixel coordinate stays where it was.
    AnimInsets margin;
    if (has_anim) {
        margin = compute_anim_extents(anim, em, rs.out_width, rs.out_height,
                                      lay.quads);
    }
    const int extra_l = static_cast<int>(std::ceil(margin.left));
    const int extra_t = static_cast<int>(std::ceil(margin.top));
    const int extra_r = static_cast<int>(std::ceil(margin.right));
    const int extra_b = static_cast<int>(std::ceil(margin.bottom));
    const int total_w = rs.out_width  + extra_l + extra_r;
    const int total_h = rs.out_height + extra_t + extra_b;
    const float draw_off_x = static_cast<float>(extra_l);
    const float draw_off_y = static_cast<float>(extra_t);

    // Per-glyph affine + opacity for the anim path (issue 0038); identity (==
    // nullptr) for static text, picked up by draw_glyphs's defaults.
    std::vector<GlyphAnim> anim_xforms;
    const std::vector<GlyphAnim>* anim_xforms_ptr = nullptr;
    if (has_anim) {
        TextAnimFrame frame =
            compute_anim_frame(anim, clip_relative_t, em, lay.quads);
        anim_xforms = std::move(frame.per_glyph);
        anim_xforms_ptr = &anim_xforms;
    }

    // Destination texture: animated text reuses a single anim_tex_ slot (re-
    // allocated only when dims change; the previous frame has been consumed
    // by the synchronous Compositor synthesis on this thread by the time we
    // re-enter). Static text allocates per cache miss and the cache owns the
    // GL texture for the lifetime of this TextPass.
    Entry e;
    e.w = total_w;
    e.h = total_h;
    if (has_anim) {
        if (anim_tex_ && (anim_tex_w_ != total_w || anim_tex_h_ != total_h)) {
            glDeleteTextures(1, &anim_tex_);
            anim_tex_ = 0;
        }
        if (!anim_tex_) {
            glGenTextures(1, &anim_tex_);
            glBindTexture(GL_TEXTURE_2D, anim_tex_);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, total_w, total_h, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glBindTexture(GL_TEXTURE_2D, 0);
            anim_tex_w_ = total_w;
            anim_tex_h_ = total_h;
            // Anim re-renders every grid_t but only this allocation moment is
            // worth a line — symmetric to the static path's cache-miss log so
            // every successful anim session leaves one record (texture size,
            // base_rect, glyph count) without spamming at 30 fps.
            AVF_INFO(TAG,
                     "anim text \"%.16s\" -> tex %u (%dx%d) base=%dx%d "
                     "margin L%d T%d R%d B%d, %zu glyph(s), stagger=%lldus",
                     spec.content.c_str(), (unsigned)anim_tex_,
                     total_w, total_h, rs.out_width, rs.out_height,
                     extra_l, extra_t, extra_r, extra_b, lay.quads.size(),
                     static_cast<long long>(anim.stagger_step.nanoseconds() / 1000));
        }
        e.tex = anim_tex_;
    } else {
        glGenTextures(1, &e.tex);
        glBindTexture(GL_TEXTURE_2D, e.tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, total_w, total_h, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindTexture(GL_TEXTURE_2D, 0);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           e.tex, 0);
    glViewport(0, 0, e.w, e.h);
    glDisable(GL_BLEND);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    // Premultiplied OVER for every layer (ADR-0037): background, then the shadow
    // copy, then fill+outline on top. The atlas gutter keeps overlapping glyph
    // quads seam-free, so OVER (not GL_MAX) is safe with multi-colour layers.
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

    auto to_ndc_x = [&](float px) { return px / e.w * 2.0f - 1.0f; };
    auto to_ndc_y = [&](float py) { return 1.0f - py / e.h * 2.0f; };

    // --- Background rounded rect ------------------------------------------
    if (rs.background_on) {
        // Rect + clamped radius resolved in core (rs.background). The anim
        // margin (issue 0038) shifts the entire static box by (draw_off_x,
        // draw_off_y) into the larger output texture; the background sits with
        // the glyphs (it does NOT animate per-glyph in v1).
        const float bx0 = rs.background.x + draw_off_x;
        const float by0 = rs.background.y + draw_off_y;
        const float bw  = rs.background.w;
        const float bh  = rs.background.h;
        const float hw = bw * 0.5f;
        const float hh = bh * 0.5f;
        const float radius = rs.background.radius;

        // pos(NDC).xy, local(px from centre).xy
        const float bv[] = {
            to_ndc_x(bx0),      to_ndc_y(by0),      -hw, -hh,
            to_ndc_x(bx0 + bw), to_ndc_y(by0),       hw, -hh,
            to_ndc_x(bx0),      to_ndc_y(by0 + bh), -hw,  hh,
            to_ndc_x(bx0 + bw), to_ndc_y(by0),       hw, -hh,
            to_ndc_x(bx0 + bw), to_ndc_y(by0 + bh),  hw,  hh,
            to_ndc_x(bx0),      to_ndc_y(by0 + bh), -hw,  hh,
        };
        glBindBuffer(GL_ARRAY_BUFFER, bg_vbo_);
        glBufferData(GL_ARRAY_BUFFER, sizeof(bv), bv, GL_DYNAMIC_DRAW);
        glUseProgram(bg_program_);
        glEnableVertexAttribArray(bg_a_pos_);
        glVertexAttribPointer(bg_a_pos_, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                              reinterpret_cast<void*>(0));
        glEnableVertexAttribArray(bg_a_local_);
        glVertexAttribPointer(bg_a_local_, 2, GL_FLOAT, GL_FALSE,
                              4 * sizeof(float),
                              reinterpret_cast<void*>(2 * sizeof(float)));
        const Rgba bc = unpack_rgba(spec.background.rgba);
        glUniform4f(bg_u_color_, bc.r, bc.g, bc.b, bc.a);
        glUniform2f(bg_u_half_, hw, hh);
        glUniform1f(bg_u_radius_, radius);
        glDrawArrays(GL_TRIANGLES, 0, 6);
        glDisableVertexAttribArray(bg_a_pos_);
        glDisableVertexAttribArray(bg_a_local_);
    }

    // --- Glyph quads (shadow pass, then fill+outline pass) ----------------
    const float aw = static_cast<float>(atlas_->width());
    const float ah = static_cast<float>(atlas_->height());
    const float outlineT = rs.outline_t;    // median units (clamped in core)
    const float soft_norm = rs.soft_norm;   // median units

    // Anim-aware glyph draw: 5 floats per vertex (pos.xy, uv.xy, alpha). When
    // `xforms` is non-null, each quad's 4 corners go through the matching
    // GlyphAnim affine (pivot+scale+rotate+translate already baked in core,
    // ADR-0034 order — issue 0038) and inherit its opacity; otherwise the
    // quads draw identically to the pre-TextAnim static path (alpha = 1).
    auto draw_glyphs = [&](float off_x, float off_y,
                           const std::vector<GlyphAnim>* xforms) {
        std::vector<float> verts;
        verts.reserve(lay.quads.size() * 6 * 5);
        auto push = [&](float px, float py, float u, float v, float a) {
            verts.push_back(to_ndc_x(px + off_x));
            verts.push_back(to_ndc_y(py + off_y));
            verts.push_back(u);
            verts.push_back(v);
            verts.push_back(a);
        };
        for (std::size_t i = 0; i < lay.quads.size(); ++i) {
            const auto& q = lay.quads[i];
            const float qx0 = q.dst_x, qy0 = q.dst_y;
            const float qx1 = q.dst_x + q.dst_w, qy1 = q.dst_y + q.dst_h;
            const float u0 = q.atlas_x / aw, v0 = q.atlas_y / ah;
            const float u1 = (q.atlas_x + q.atlas_w) / aw;
            const float v1 = (q.atlas_y + q.atlas_h) / ah;

            float m00 = 1.0f, m01 = 0.0f, m10 = 0.0f, m11 = 1.0f;
            float tx = 0.0f, ty = 0.0f, alpha = 1.0f;
            if (xforms && i < xforms->size()) {
                const GlyphAnim& g = (*xforms)[i];
                m00 = g.m00; m01 = g.m01; m10 = g.m10; m11 = g.m11;
                tx  = g.tx;  ty  = g.ty;  alpha = g.opacity;
            }
            const auto apply = [&](float x, float y) {
                return std::pair<float, float>{
                    m00 * x + m01 * y + tx,
                    m10 * x + m11 * y + ty};
            };
            const auto [x00, y00] = apply(qx0, qy0);
            const auto [x10, y10] = apply(qx1, qy0);
            const auto [x01, y01] = apply(qx0, qy1);
            const auto [x11, y11] = apply(qx1, qy1);
            push(x00, y00, u0, v0, alpha);
            push(x10, y10, u1, v0, alpha);
            push(x01, y01, u0, v1, alpha);
            push(x10, y10, u1, v0, alpha);
            push(x11, y11, u1, v1, alpha);
            push(x01, y01, u0, v1, alpha);
        }
        glBindBuffer(GL_ARRAY_BUFFER, vbo_);
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(verts.size() * sizeof(float)),
                     verts.data(), GL_DYNAMIC_DRAW);
        const GLsizei stride = 5 * sizeof(float);
        glEnableVertexAttribArray(a_pos_);
        glVertexAttribPointer(a_pos_, 2, GL_FLOAT, GL_FALSE, stride,
                              reinterpret_cast<void*>(0));
        glEnableVertexAttribArray(a_uv_);
        glVertexAttribPointer(a_uv_, 2, GL_FLOAT, GL_FALSE, stride,
                              reinterpret_cast<void*>(2 * sizeof(float)));
        glEnableVertexAttribArray(a_alpha_);
        glVertexAttribPointer(a_alpha_, 1, GL_FLOAT, GL_FALSE, stride,
                              reinterpret_cast<void*>(4 * sizeof(float)));
        glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(verts.size() / 5));
        glDisableVertexAttribArray(a_pos_);
        glDisableVertexAttribArray(a_uv_);
        glDisableVertexAttribArray(a_alpha_);
    };

    glUseProgram(program_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, atlas_tex_);
    glUniform1i(u_atlas_, 0);

    const Rgba fill = unpack_rgba(spec.fill_rgba);
    const Rgba oline = unpack_rgba(spec.outline.rgba);
    const bool has_outline = spec.outline.width > 0.0f && oline.a > 0.0f;

    if (spec.shadow.enabled) {
        const Rgba sh = unpack_rgba(spec.shadow.rgba);
        glUniform1i(u_shadow_, 1);
        glUniform4f(u_outline_, sh.r, sh.g, sh.b, sh.a);
        glUniform1f(u_outlineT_, outlineT);  // shadow copies the outlined shape
        glUniform1f(u_soft_, soft_norm);
        glUniform4f(u_fill_, 0.0f, 0.0f, 0.0f, 0.0f);
        draw_glyphs(draw_off_x + rs.shadow_dx_px,
                    draw_off_y + rs.shadow_dy_px, anim_xforms_ptr);
    }

    glUniform1i(u_shadow_, 0);
    glUniform4f(u_fill_, fill.r, fill.g, fill.b, fill.a);
    glUniform4f(u_outline_, oline.r, oline.g, oline.b, has_outline ? oline.a : 0.0f);
    glUniform1f(u_outlineT_, has_outline ? outlineT : 0.0f);
    glUniform1f(u_soft_, 0.0f);
    draw_glyphs(draw_off_x, draw_off_y, anim_xforms_ptr);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_BLEND);
    glFinish();

    if (has_anim) {
        // Animated text bypasses the content cache (every grid_t re-renders);
        // base_rect_in_texture tells the Compositor to fit the static box,
        // letting per-glyph anim overdraw into the margin and clip only at
        // the canvas (ADR-0038).
        CachedFrame f = as_frame(e);
        f.base_rect_x = draw_off_x;
        f.base_rect_y = draw_off_y;
        f.base_rect_w = static_cast<float>(rs.out_width);
        f.base_rect_h = static_cast<float>(rs.out_height);
        return f;
    }

    cache_[key] = e;
    AVF_INFO(TAG,
             "rendered text \"%.16s\" -> tex %u (%dx%d), %zu glyph(s), "
             "outline=%d shadow=%d bg=%d",
             spec.content.c_str(), (unsigned)e.tex, e.w, e.h, lay.quads.size(),
             has_outline ? 1 : 0, spec.shadow.enabled ? 1 : 0,
             spec.background.enabled ? 1 : 0);
    return as_frame(e);
}

void TextPass::teardown() noexcept {
    for (auto& [k, e] : cache_) {
        if (e.tex) glDeleteTextures(1, &e.tex);
    }
    cache_.clear();
    if (anim_tex_)   { glDeleteTextures(1, &anim_tex_);  anim_tex_ = 0; }
    anim_tex_w_ = anim_tex_h_ = 0;
    if (atlas_tex_)  { glDeleteTextures(1, &atlas_tex_); atlas_tex_ = 0; }
    if (vbo_)        { glDeleteBuffers(1, &vbo_);         vbo_ = 0; }
    if (bg_vbo_)     { glDeleteBuffers(1, &bg_vbo_);      bg_vbo_ = 0; }
    if (fbo_)        { glDeleteFramebuffers(1, &fbo_);    fbo_ = 0; }
    if (program_)    { glDeleteProgram(program_);          program_ = 0; }
    if (bg_program_) { glDeleteProgram(bg_program_);       bg_program_ = 0; }
    atlas_.reset();
    face_.reset();
    atlas_glyphs_uploaded_ = -1;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
