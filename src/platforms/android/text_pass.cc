// Text Pass GL half (ADR-0036). See text_pass.h.
#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include "avf/platforms/android/text_pass.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include "avf/api/text_cache_key.h"  // text_cache_key
#include "avf/core/logger.h"
#include "avf/core/text_anim.h"
#include "avf/core/text_fill.h"  // resolve_gradient_axis / resolve_gradient_fill
#include "avf/core/text_layout.h"
#include "avf/platforms/android/gl_util.h"  // gl_build_program

namespace avf {
namespace android {

namespace {
constexpr const char* TAG = "TextPass";

// Fixed MSDF generation size + spread border for the shared glyph atlas. MSDF is
// resolution-independent for SCALING, but two generation parameters set the
// quality ceiling for dense CJK glyphs:
//   - kAtlasPxEm: the raster resolution a glyph's shape is captured at. 48 captures
//     CJK detail; bumping it is QUADRATIC in both gen time and atlas VRAM
//     (≈(px_em+2·pad)²), so it is NOT the lever to chase crispness with.
//   - kAtlasPad: half the MSDF distance spread (px_range = 2·pad). This is the real
//     crispness/weight lever. At pad=6 the spread is 12px — WIDER than a CJK
//     stroke (~4–5px at 48px em), so a stroke's two edges' distance fields overlap,
//     the median never crosses the edge between them, and strokes render FATTENED +
//     round-cornered + soft. pad=3 (px_range=6) keeps the spread under the stroke
//     width, so strokes stay thin and corners stay sharp (closer to 剪映). It still
//     leaves enough band for the default no-outline path; outline/shadow/glow reach
//     (ADR-0037) is capped by this spread, which is the deliberate trade.
// kAtlasPxEm MUST match the size measure_text() builds its transient atlas at
// (editor.cc) so resolved ink insets / text-box geometry line up with the texture.
constexpr int kAtlasPxEm = 48;
constexpr int kAtlasPad  = 3;

// GL_MAX_TEXTURE_SIZE, queried once (requires a current context; callers query
// only after ensure_program() succeeds). The supersample clamp uses this as the
// hard ceiling on the text raster's longest side so a high render_scale on a
// long line can never fail texture allocation. Conservative 2048 fallback if
// the query yields nothing.
int gl_max_texture_side() {
    static int cached = 0;
    if (cached == 0) {
        GLint v = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &v);
        cached = v > 0 ? v : 2048;
    }
    return cached;
}

// Per-vertex alpha rides alongside pos/uv so per-glyph TextAnim opacity (issue
// 0038) attenuates the MSDF coverage on the way out. Static text just sets
// every vertex's alpha to 1.0 so the static path is bit-identical to before.
constexpr const char* kTextVertexShader = R"(#version 300 es
in vec2 a_pos;
in vec2 a_uv;
in float a_alpha;
in vec2 a_block;
out vec2 v_uv;
out float v_alpha;
out vec2 v_block;
void main() {
    gl_Position = vec4(a_pos, 0.0, 1.0);
    v_uv = a_uv;
    v_alpha = a_alpha;
    v_block = a_block;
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
in  vec2 v_block;
out vec4 o;
uniform sampler2D u_atlas;
uniform vec4      u_fill;      // straight RGBA (solid fill)
uniform vec4      u_outline;   // straight RGBA (a=0 => no outline)
uniform float     u_outlineT;  // outline half-width, median units
uniform float     u_soft;      // extra softness, median units (shadow)
uniform int       u_shadow;    // 1 = shadow pass
uniform int       u_gradN;     // gradient stop count; 0 => solid u_fill
uniform vec4      u_gradAxis;  // dir.xy, origin, length (resolve_gradient_axis)
uniform float     u_gradPos[8];// stop positions, ascending
uniform vec4      u_gradCol[8];// stop colours, straight RGBA
float md(vec3 m) { return max(min(m.r, m.g), min(max(m.r, m.g), m.b)); }
// Whole-block linear Gradient Fill (CONTEXT "Gradient Fill"): the fragment's
// static block position projects onto the axis to t in [0,1], then a piecewise
// lerp across the stops. Anchored to v_block (the pre-anim layout position) so
// animated glyphs keep their colour.
vec4 fill_color() {
    if (u_gradN < 2) return u_fill;
    float t = clamp((dot(v_block, u_gradAxis.xy) - u_gradAxis.z) /
                    u_gradAxis.w, 0.0, 1.0);
    vec4 col = u_gradCol[0];
    // 7 == kMaxGradientStops - 1 segments (GLSL can't see the C++ constant); the
    // inner break stops at the active stop count.
    for (int i = 0; i < 7; ++i) {
        if (i + 1 >= u_gradN) break;
        float a = u_gradPos[i];
        float b = u_gradPos[i + 1];
        float local = clamp((t - a) / max(b - a, 1e-5), 0.0, 1.0);
        col = mix(col, u_gradCol[i + 1], local);
    }
    return col;
}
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
    vec4  f  = fill_color();
    float fa = f.a * covF;
    vec3  fc = f.rgb * fa;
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
    a_block_    = glGetAttribLocation(program_, "a_block");
    u_atlas_    = glGetUniformLocation(program_, "u_atlas");
    u_fill_     = glGetUniformLocation(program_, "u_fill");
    u_outline_  = glGetUniformLocation(program_, "u_outline");
    u_outlineT_ = glGetUniformLocation(program_, "u_outlineT");
    u_soft_     = glGetUniformLocation(program_, "u_soft");
    u_shadow_   = glGetUniformLocation(program_, "u_shadow");
    u_gradN_    = glGetUniformLocation(program_, "u_gradN");
    u_gradAxis_ = glGetUniformLocation(program_, "u_gradAxis");
    u_gradPos_  = glGetUniformLocation(program_, "u_gradPos");
    u_gradCol_  = glGetUniformLocation(program_, "u_gradCol");
    glGenBuffers(1, &vbo_);
    glGenFramebuffers(1, &fbo_);
    return true;
}

// 外发光 (ADR-0039): a fullscreen triangle (no vertex buffer; positions from
// gl_VertexID) used for both separable-gaussian blur passes and the colourise-
// compose pass. One program: u_taps>0 blurs along u_step; u_taps=0 just samples
// the centre, and u_color multiplies the (premultiplied) result — white for the
// blur passes, the glow colour×intensity for compose.
constexpr const char* kGlowVertexShader = R"(#version 300 es
out vec2 v_uv;
void main() {
    float x = (gl_VertexID == 1) ? 3.0 : -1.0;
    float y = (gl_VertexID == 2) ? 3.0 : -1.0;
    gl_Position = vec4(x, y, 0.0, 1.0);
    v_uv = vec2((x + 1.0) * 0.5, (y + 1.0) * 0.5);
}
)";

constexpr const char* kGlowFragShader = R"(#version 300 es
precision highp float;
in  vec2 v_uv;
out vec4 o;
uniform sampler2D u_src;
uniform vec2      u_step;   // per-tap uv offset (0 => compose, sample centre)
uniform int       u_taps;   // taps per side
uniform float     u_sigma;  // gaussian sigma, tap units
uniform vec4      u_color;   // premultiplied colourise (white for blur passes)
void main() {
    vec4  sum  = texture(u_src, v_uv);
    float wsum = 1.0;
    for (int i = 1; i <= 64; ++i) {
        if (i > u_taps) break;
        float w = exp(-0.5 * float(i) * float(i) / (u_sigma * u_sigma));
        sum  += texture(u_src, v_uv + u_step * float(i)) * w;
        sum  += texture(u_src, v_uv - u_step * float(i)) * w;
        wsum += 2.0 * w;
    }
    o = (sum / wsum) * u_color;
}
)";

bool TextPass::ensure_glow_program() noexcept {
    if (glow_program_) return true;
    glow_program_ = gl_build_program(kGlowVertexShader, kGlowFragShader);
    if (!glow_program_) {
        AVF_ERROR(TAG, "text glow program build failed");
        return false;
    }
    glow_u_src_   = glGetUniformLocation(glow_program_, "u_src");
    glow_u_step_  = glGetUniformLocation(glow_program_, "u_step");
    glow_u_taps_  = glGetUniformLocation(glow_program_, "u_taps");
    glow_u_sigma_ = glGetUniformLocation(glow_program_, "u_sigma");
    glow_u_color_ = glGetUniformLocation(glow_program_, "u_color");
    return true;
}

void TextPass::composite_glow_prepass(
    GLuint target_tex, int total_w, int total_h, float glow_px, bool has_outline,
    float outlineT, float cr, float cg, float cb, float ca,
    const std::function<void()>& draw_silhouette) noexcept {
    // Ping-pong scratch reallocated when the output size changes, like anim_tex_.
    if (glow_tex_a_ && (glow_tex_w_ != total_w || glow_tex_h_ != total_h)) {
        glDeleteTextures(1, &glow_tex_a_); glow_tex_a_ = 0;
        glDeleteTextures(1, &glow_tex_b_); glow_tex_b_ = 0;
    }
    if (!glow_tex_a_) {
        auto alloc = [&](GLuint& t) {
            glGenTextures(1, &t);
            glBindTexture(GL_TEXTURE_2D, t);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, total_w, total_h, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        };
        alloc(glow_tex_a_);
        alloc(glow_tex_b_);
        glBindTexture(GL_TEXTURE_2D, 0);
        glow_tex_w_ = total_w;
        glow_tex_h_ = total_h;
    }

    // 1) Silhouette coverage (premultiplied white) of the OUTLINED shape, via the
    //    still-bound glyph program in shadow (single-colour) mode. The glyph
    //    shader derives coverage from the atlas on unit 0; the allocation block
    //    above leaves unit 0 unbound, so rebind the atlas here or the silhouette
    //    samples nothing and the glow comes out blank.
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, atlas_tex_);
    glUniform1i(u_atlas_, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, glow_tex_a_, 0);
    glDisable(GL_BLEND);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUniform1i(u_shadow_, 1);
    glUniform4f(u_outline_, 1.0f, 1.0f, 1.0f, 1.0f);
    glUniform1f(u_outlineT_, has_outline ? outlineT : 0.0f);
    glUniform1f(u_soft_, 0.0f);
    glUniform1i(u_gradN_, 0);
    draw_silhouette();

    // 2) Separable gaussian blur, radius glow_px. Taps are capped so the loop
    //    stays bounded; beyond the cap each tap steps >1px (the deferred half-res
    //    path would do better — ADR-0039).
    const int taps = std::clamp(static_cast<int>(std::ceil(glow_px)), 1, 64);
    const float step_px = glow_px / static_cast<float>(taps);
    const float sigma   = std::max(static_cast<float>(taps) / 3.0f, 1.0f);
    glUseProgram(glow_program_);
    glDisable(GL_BLEND);
    glActiveTexture(GL_TEXTURE0);
    glUniform1i(glow_u_src_, 0);
    glUniform1i(glow_u_taps_, taps);
    glUniform1f(glow_u_sigma_, sigma);
    glUniform4f(glow_u_color_, 1.0f, 1.0f, 1.0f, 1.0f);
    // Horizontal a -> b.
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, glow_tex_b_, 0);
    glBindTexture(GL_TEXTURE_2D, glow_tex_a_);
    glUniform2f(glow_u_step_, step_px / static_cast<float>(total_w), 0.0f);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    // Vertical b -> a.
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, glow_tex_a_, 0);
    glBindTexture(GL_TEXTURE_2D, glow_tex_b_);
    glUniform2f(glow_u_step_, 0.0f, step_px / static_cast<float>(total_h));
    glDrawArrays(GL_TRIANGLES, 0, 3);

    // 3) Composite the blurred coverage, colourised (premultiplied), OVER the
    //    text texture — above shadow, below the upcoming outline+fill.
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, target_tex, 0);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glBindTexture(GL_TEXTURE_2D, glow_tex_a_);
    glUniform2f(glow_u_step_, 0.0f, 0.0f);
    glUniform1i(glow_u_taps_, 0);
    glUniform4f(glow_u_color_, cr, cg, cb, ca);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    // Restore the glyph program + atlas binding for the caller's fill pass.
    glUseProgram(program_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, atlas_tex_);
    glUniform1i(u_atlas_, 0);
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

bool TextPass::prewarm(const std::vector<unsigned char>& font_bytes) {
    // Do the content-independent one-time work up front (see header). ensure_font
    // parses the (big CJK) font; ensure_program / ensure_bg_program trigger the
    // driver's shader compile. The first real render then only pays its own
    // glyph MSDF, not this ~30ms spike.
    const bool ok_font = ensure_font(font_bytes);
    const bool ok_prog = ensure_program();
    const bool ok_bg   = ensure_bg_program();
    return ok_font && ok_prog && ok_bg;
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
    // Fit the tight glyph box (not the full inked texture) into the clip dst so
    // outline/shadow/glow/background spill OUTSIDE dst and the 字号 stays put as
    // they grow (the fix for "调描边时字在抖/变大"). Falls back to the whole texture
    // when the tight box wasn't recorded (base_w/h == 0): for un-decorated text
    // the insets are ~0 so the tight box already equals the texture — bit-identical
    // to the pre-base_rect behaviour.
    if (e.base_w > 0.0f && e.base_h > 0.0f) {
        f.base_rect_x = e.base_x;
        f.base_rect_y = e.base_y;
        f.base_rect_w = e.base_w;
        f.base_rect_h = e.base_h;
    } else {
        f.base_rect_x = 0.0f;
        f.base_rect_y = 0.0f;
        f.base_rect_w = static_cast<float>(e.w);
        f.base_rect_h = static_cast<float>(e.h);
    }
    return f;
}

CachedFrame TextPass::render(const TextSpec& spec, const TextAnim& anim,
                             ClockTime clip_relative_t,
                             int canvas_w, int canvas_h,
                             const std::vector<unsigned char>& font_bytes,
                             float render_scale) {
    CachedFrame empty;
    if (spec.content.empty() || canvas_w <= 0 || canvas_h <= 0) return empty;

    // Supersample to the clip's on-screen scale: the em (and the wrap width,
    // below) grow with `render_scale` so the texture carries enough texels for
    // the composite's magnify, while the box aspect — hence aspect-fit placement
    // — is unchanged. Clamp to >=1 (minified text needs no extra texels).
    if (!(render_scale >= 1.0f)) render_scale = 1.0f;
    // `display_px`/`em` track `render_scale`; both may be reduced below if the
    // supersampled box would exceed GL_MAX_TEXTURE_SIZE (see the clamp after the
    // first layout).
    float display_px =
        spec.size * static_cast<float>(canvas_h) * render_scale;
    if (display_px <= 0.0f) return empty;
    float em = display_px;

    // ADR-0036 §8 static-cache fast path requires an EMPTY TextAnim: the
    // moment any curve is non-empty, every grid_t evaluates a different
    // per-glyph state, so the cache would store stale results. Empty anim ⇒
    // identical to the pre-issue-0038 path (bit-for-bit cache key, identity
    // GlyphAnim implicitly via nullptr xforms below). The "does this anim do
    // anything" predicate is owned by TextAnim itself (issue 0038).
    const bool has_anim = !anim.empty();

    // 外发光 (ADR-0039) is active only with a positive radius/intensity and a
    // visible colour; resolved here (depends only on `spec`) so the cache key,
    // the style resolve, and the pre-pass all share one predicate.
    const Rgba glow_c = unpack_rgba(spec.glow.rgba);
    const bool glow_active = spec.glow.enabled && spec.glow.radius > 0.0f &&
                             spec.glow.intensity > 0.0f && glow_c.a > 0.0f;

    // Gradient Fill normalised once in core (sorted/clamped/capped). Shared by
    // the cache key (canonical, order-independent) and the fill draw below; axis
    // geometry stays a separate resolve (it needs the output box dimensions).
    std::vector<GradientStopU32> grad_stops;
    grad_stops.reserve(spec.gradient.stops.size());
    for (const auto& s : spec.gradient.stops)
        grad_stops.push_back({s.position, s.rgba});
    const GradientFill gfill = resolve_gradient_fill(grad_stops);

    // Cache key: identical text + style + size/canvas reuses its texture. The
    // "identical key <=> identical texture" invariant lives in core (host-tested).
    const std::string key =
        text_cache_key(spec, canvas_w, canvas_h, gfill, glow_active, render_scale);
    if (!has_anim) {
        if (auto it = cache_.find(key); it != cache_.end()) {
            // Touch: move to MRU front so the LRU cap evicts truly cold entries.
            lru_.splice(lru_.begin(), lru_, it->second.lru_it);
            return as_frame(it->second);
        }
    }

    // One-time diagnostics for the first display of a text block (cache miss /
    // non-anim). CJK first-encounter MSDF generation + big-font parse are the
    // suspected cost; time them so the bottleneck is measured, not guessed.
    using clk = std::chrono::steady_clock;
    const auto t_render0 = clk::now();
    const bool font_was_loaded = face_.has_value();
    const auto t_font0 = clk::now();
    if (!ensure_font(font_bytes)) return empty;
    const double font_ms =
        std::chrono::duration<double, std::milli>(clk::now() - t_font0).count();
    if (!ensure_program())        return empty;
    if (!ensure_bg_program())     return empty;

    const std::size_t glyphs_before = atlas_->glyph_count();

    TextBlockOpts opts;
    opts.align            = to_core_align(spec.align);
    opts.letter_spacing_em = spec.letter_spacing;
    opts.line_spacing     = spec.line_spacing;
    opts.wrap_width_px =
        spec.wrap_width > 0.0f
            ? spec.wrap_width * static_cast<float>(canvas_w) * render_scale
            : 0.0f;

    const auto t_layout0 = clk::now();
    TextLayout tight =
        layout_text_block(*face_, *atlas_, spec.content, display_px, opts);

    // GL_MAX_TEXTURE_SIZE guard: a high supersample on a long line can push the
    // raster box past the driver's max texture side (alloc fails -> black text)
    // or into excessive VRAM. If so, shrink render_scale just enough to fit and
    // re-layout once (glyphs are already in the atlas, so the second layout is
    // cheap and adds no MSDF cost). Short text keeps the full requested scale.
    if (render_scale > 1.0f && !tight.quads.empty()) {
        const int longest = std::max(tight.out_width, tight.out_height);
        const int budget   = gl_max_texture_side();
        if (longest > budget) {
            const float shrink = static_cast<float>(budget) /
                                 static_cast<float>(longest);
            render_scale = std::max(1.0f, render_scale * shrink);
            display_px = spec.size * static_cast<float>(canvas_h) * render_scale;
            em = display_px;
            opts.wrap_width_px =
                spec.wrap_width > 0.0f
                    ? spec.wrap_width * static_cast<float>(canvas_w) * render_scale
                    : 0.0f;
            tight = layout_text_block(*face_, *atlas_, spec.content, display_px,
                                      opts);
        }
    }

    const double layout_ms =
        std::chrono::duration<double, std::milli>(clk::now() - t_layout0).count();
    if (tight.quads.empty() || tight.out_width <= 0 || tight.out_height <= 0) {
        return empty;
    }
    const std::size_t glyphs_new = atlas_->glyph_count() - glyphs_before;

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
    em_style.glow_on     = glow_active;
    em_style.glow_radius = spec.glow.radius;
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
                                      lay.quads, rs.glow_px);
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
    // Tight glyph box within the texture (excludes outline/shadow/glow/background
    // insets + any anim margin). The Compositor fits this into the clip dst, so
    // the on-screen 字号 depends ONLY on the decoration-independent glyph box —
    // changing the outline grows the texture/decorations OUTSIDE dst and never
    // resizes or jitters the letter. (Anim overrides base_rect below with the full
    // static box so per-glyph overdraw spills into the margin instead.)
    e.base_x = draw_off_x + rs.insets.left;
    e.base_y = draw_off_y + rs.insets.top;
    e.base_w = static_cast<float>(tight.out_width);
    e.base_h = static_cast<float>(tight.out_height);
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
        verts.reserve(lay.quads.size() * 6 * 7);
        // `bx,by` is the glyph corner's STATIC block position (px, relative to
        // base_rect top-left) for Gradient Fill — anchored pre-anim so animated
        // glyphs keep their colour (CONTEXT "Gradient Fill").
        auto push = [&](float px, float py, float u, float v, float a,
                        float bx, float by) {
            verts.push_back(to_ndc_x(px + off_x));
            verts.push_back(to_ndc_y(py + off_y));
            verts.push_back(u);
            verts.push_back(v);
            verts.push_back(a);
            verts.push_back(bx);
            verts.push_back(by);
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
            push(x00, y00, u0, v0, alpha, qx0, qy0);
            push(x10, y10, u1, v0, alpha, qx1, qy0);
            push(x01, y01, u0, v1, alpha, qx0, qy1);
            push(x10, y10, u1, v0, alpha, qx1, qy0);
            push(x11, y11, u1, v1, alpha, qx1, qy1);
            push(x01, y01, u0, v1, alpha, qx0, qy1);
        }
        glBindBuffer(GL_ARRAY_BUFFER, vbo_);
        glBufferData(GL_ARRAY_BUFFER,
                     static_cast<GLsizeiptr>(verts.size() * sizeof(float)),
                     verts.data(), GL_DYNAMIC_DRAW);
        const GLsizei stride = 7 * sizeof(float);
        glEnableVertexAttribArray(a_pos_);
        glVertexAttribPointer(a_pos_, 2, GL_FLOAT, GL_FALSE, stride,
                              reinterpret_cast<void*>(0));
        glEnableVertexAttribArray(a_uv_);
        glVertexAttribPointer(a_uv_, 2, GL_FLOAT, GL_FALSE, stride,
                              reinterpret_cast<void*>(2 * sizeof(float)));
        glEnableVertexAttribArray(a_alpha_);
        glVertexAttribPointer(a_alpha_, 1, GL_FLOAT, GL_FALSE, stride,
                              reinterpret_cast<void*>(4 * sizeof(float)));
        if (a_block_ >= 0) {
            glEnableVertexAttribArray(a_block_);
            glVertexAttribPointer(a_block_, 2, GL_FLOAT, GL_FALSE, stride,
                                  reinterpret_cast<void*>(5 * sizeof(float)));
        }
        glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(verts.size() / 7));
        glDisableVertexAttribArray(a_pos_);
        glDisableVertexAttribArray(a_uv_);
        glDisableVertexAttribArray(a_alpha_);
        if (a_block_ >= 0) glDisableVertexAttribArray(a_block_);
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

    // --- 外发光 offscreen pre-pass (ADR-0039) ------------------------------
    // The whole bloom (silhouette → blur → composite UNDER the text) is owned by
    // composite_glow_prepass; it runs every frame for animated text (the blur
    // follows the post-anim coverage) and is baked into the cache for static
    // text. The silhouette is the caller's glyph draw (single-colour mode set
    // inside the helper). Glow colour is premultiplied by intensity here.
    if (glow_active && ensure_glow_program()) {
        const float gi = spec.glow.intensity;
        composite_glow_prepass(
            e.tex, total_w, total_h, rs.glow_px, has_outline, outlineT,
            glow_c.r * glow_c.a * gi, glow_c.g * glow_c.a * gi,
            glow_c.b * glow_c.a * gi, glow_c.a * gi,
            [&] { draw_glyphs(draw_off_x, draw_off_y, anim_xforms_ptr); });
    }

    glUniform1i(u_shadow_, 0);
    glUniform4f(u_fill_, fill.r, fill.g, fill.b, fill.a);
    glUniform4f(u_outline_, oline.r, oline.g, oline.b, has_outline ? oline.a : 0.0f);
    glUniform1f(u_outlineT_, has_outline ? outlineT : 0.0f);
    glUniform1f(u_soft_, 0.0f);

    // Gradient Fill (CONTEXT "Gradient Fill"): >= 2 stops switch the fill from
    // the solid u_fill to a whole-block linear gradient. Stops are normalised in
    // core (`gfill`); only the axis is resolved here against the static box
    // (rs.out_width/height) so the angle reads true regardless of aspect, and the
    // shader samples it at each fragment's static block position.
    if (gfill.active) {
        const GradientAxis ax = resolve_gradient_axis(
            spec.gradient.angle_deg, static_cast<float>(rs.out_width),
            static_cast<float>(rs.out_height));
        glUniform4f(u_gradAxis_, ax.dir_x, ax.dir_y, ax.origin, ax.length);
        glUniform1fv(u_gradPos_, kMaxGradientStops, gfill.position);
        glUniform4fv(u_gradCol_, kMaxGradientStops, gfill.color);
    }
    glUniform1i(u_gradN_, gfill.active ? gfill.count : 0);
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

    lru_.push_front(key);
    e.lru_it = lru_.begin();
    cache_[key] = e;
    // Bound the texture pool (LRU): evict the coldest entries beyond the cap and
    // free their GL textures here on the worker/GL thread. Never touches the entry
    // just inserted (it is at the front) nor the in-flight frame (front-most), so
    // a live colour/HSV drag can no longer leak textures to OOM.
    while (cache_.size() > kMaxCacheEntries && !lru_.empty()) {
        const std::string victim = lru_.back();
        lru_.pop_back();
        if (auto vit = cache_.find(victim); vit != cache_.end()) {
            if (vit->second.tex) glDeleteTextures(1, &vit->second.tex);
            cache_.erase(vit);
        }
    }
    const double total_ms =
        std::chrono::duration<double, std::milli>(clk::now() - t_render0).count();
    AVF_INFO(TAG,
             "rendered text \"%.16s\" -> tex %u (%dx%d), %zu glyph(s), "
             "outline=%d shadow=%d bg=%d glow=%d | TIMING total=%.1fms "
             "font_parse=%.1fms(first=%d) layout+msdf=%.1fms new_glyphs=%zu",
             spec.content.c_str(), (unsigned)e.tex, e.w, e.h, lay.quads.size(),
             has_outline ? 1 : 0, spec.shadow.enabled ? 1 : 0,
             spec.background.enabled ? 1 : 0, glow_active ? 1 : 0,
             total_ms, font_ms, font_was_loaded ? 0 : 1, layout_ms, glyphs_new);
    return as_frame(e);
}

void TextPass::teardown() noexcept {
    for (auto& [k, e] : cache_) {
        if (e.tex) glDeleteTextures(1, &e.tex);
    }
    cache_.clear();
    lru_.clear();
    if (anim_tex_)   { glDeleteTextures(1, &anim_tex_);  anim_tex_ = 0; }
    anim_tex_w_ = anim_tex_h_ = 0;
    if (glow_tex_a_) { glDeleteTextures(1, &glow_tex_a_); glow_tex_a_ = 0; }
    if (glow_tex_b_) { glDeleteTextures(1, &glow_tex_b_); glow_tex_b_ = 0; }
    glow_tex_w_ = glow_tex_h_ = 0;
    if (atlas_tex_)  { glDeleteTextures(1, &atlas_tex_); atlas_tex_ = 0; }
    if (vbo_)        { glDeleteBuffers(1, &vbo_);         vbo_ = 0; }
    if (bg_vbo_)     { glDeleteBuffers(1, &bg_vbo_);      bg_vbo_ = 0; }
    if (fbo_)        { glDeleteFramebuffers(1, &fbo_);    fbo_ = 0; }
    if (program_)    { glDeleteProgram(program_);          program_ = 0; }
    if (bg_program_) { glDeleteProgram(bg_program_);       bg_program_ = 0; }
    if (glow_program_) { glDeleteProgram(glow_program_);   glow_program_ = 0; }
    atlas_.reset();
    face_.reset();
    atlas_glyphs_uploaded_ = -1;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
