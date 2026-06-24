// Text Pass GL half (ADR-0036). See text_pass.h.
#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include "avf/platforms/android/text_pass.h"

#include <algorithm>
#include <cstdio>

#include "avf/core/logger.h"
#include "avf/core/text_layout.h"
#include "avf/platforms/android/gl_util.h"  // gl_build_program

namespace avf {
namespace android {

namespace {
constexpr const char* TAG = "TextPass";

// Fixed MSDF generation size + spread border for the shared glyph atlas. MSDF is
// resolution-independent, so one atlas serves every display size; these only
// trade atlas memory vs. edge-band headroom.
constexpr int kAtlasPxEm = 48;
constexpr int kAtlasPad  = 6;

constexpr const char* kTextVertexShader = R"(#version 300 es
in vec2 a_pos;
in vec2 a_uv;
out vec2 v_uv;
void main() {
    gl_Position = vec4(a_pos, 0.0, 1.0);
    v_uv = a_uv;
}
)";

// MSDF reconstruction: the median of the 3 channels is the signed distance;
// fwidth gives a screen-space anti-aliased edge that is resolution-independent
// (no px_range uniform needed). Output is PREMULTIPLIED (rgb = fill*coverage)
// with coverage in alpha. Adjacent glyph quads overlap (each atlas cell carries
// a 2*pad spread border), so the pass blends with glBlendEquation(GL_MAX): the
// overlap takes the MAX of the two coverages instead of OVER-compositing them,
// which would sum two ~0.3 anti-aliased tails into a ~0.5 white seam between
// glyphs (ADR-0036). Premultiplied output makes MAX correct for single-colour
// fill, and is exactly what the composite expects downstream.
constexpr const char* kTextFragShader = R"(#version 300 es
precision highp float;
in  vec2 v_uv;
out vec4 o;
uniform sampler2D u_atlas;
uniform vec4      u_fill;
float md(vec3 m) { return max(min(m.r, m.g), min(max(m.r, m.g), m.b)); }
void main() {
    float d   = md(texture(u_atlas, v_uv).rgb) - 0.5;
    float aa  = fwidth(d);
    float cov = smoothstep(-aa, aa, d);
    float a   = u_fill.a * cov;
    o = vec4(u_fill.rgb * a, a);
}
)";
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
    a_pos_   = glGetAttribLocation(program_, "a_pos");
    a_uv_    = glGetAttribLocation(program_, "a_uv");
    u_atlas_ = glGetUniformLocation(program_, "u_atlas");
    u_fill_  = glGetUniformLocation(program_, "u_fill");
    glGenBuffers(1, &vbo_);
    glGenFramebuffers(1, &fbo_);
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
    return f;
}

CachedFrame TextPass::render(const TextSpec& spec, int canvas_w, int canvas_h,
                             const std::vector<unsigned char>& font_bytes) {
    CachedFrame empty;
    if (spec.content.empty() || canvas_w <= 0 || canvas_h <= 0) return empty;

    const float display_px = spec.size * static_cast<float>(canvas_h);
    if (display_px <= 0.0f) return empty;

    // Cache key: identical text at the same size/colour/canvas reuses its texture.
    char buf[64];
    std::snprintf(buf, sizeof(buf), "|%u|%.3f|%dx%d", spec.fill_rgba, display_px,
                  canvas_w, canvas_h);
    const std::string key = spec.content + buf;
    if (auto it = cache_.find(key); it != cache_.end()) {
        return as_frame(it->second);
    }

    if (!ensure_font(font_bytes)) return empty;
    if (!ensure_program())        return empty;

    const TextLayout lay =
        layout_text_line(*face_, *atlas_, spec.content, display_px);
    if (lay.quads.empty() || lay.out_width <= 0 || lay.out_height <= 0) {
        return empty;
    }

    upload_atlas();  // atlas now holds every glyph this line needs

    Entry e;
    e.w = lay.out_width;
    e.h = lay.out_height;
    glGenTextures(1, &e.tex);
    glBindTexture(GL_TEXTURE_2D, e.tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, e.w, e.h, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);

    glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           e.tex, 0);
    glViewport(0, 0, e.w, e.h);
    glDisable(GL_BLEND);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    // Build the per-glyph triangle vertices: dst rect (text-box px, top-left
    // origin) → NDC, atlas rect (texels) → normalised uv.
    const float aw = static_cast<float>(atlas_->width());
    const float ah = static_cast<float>(atlas_->height());
    std::vector<float> verts;
    verts.reserve(lay.quads.size() * 6 * 4);
    auto push = [&](float px, float py, float u, float v) {
        verts.push_back(px / e.w * 2.0f - 1.0f);
        verts.push_back(1.0f - py / e.h * 2.0f);
        verts.push_back(u);
        verts.push_back(v);
    };
    for (const auto& q : lay.quads) {
        const float x0 = q.dst_x, y0 = q.dst_y;
        const float x1 = q.dst_x + q.dst_w, y1 = q.dst_y + q.dst_h;
        const float u0 = q.atlas_x / aw, v0 = q.atlas_y / ah;
        const float u1 = (q.atlas_x + q.atlas_w) / aw;
        const float v1 = (q.atlas_y + q.atlas_h) / ah;
        push(x0, y0, u0, v0); push(x1, y0, u1, v0); push(x0, y1, u0, v1);
        push(x1, y0, u1, v0); push(x1, y1, u1, v1); push(x0, y1, u0, v1);
    }

    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glBufferData(GL_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(verts.size() * sizeof(float)),
                 verts.data(), GL_DYNAMIC_DRAW);

    glUseProgram(program_);
    glEnableVertexAttribArray(a_pos_);
    glVertexAttribPointer(a_pos_, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          reinterpret_cast<void*>(0));
    glEnableVertexAttribArray(a_uv_);
    glVertexAttribPointer(a_uv_, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          reinterpret_cast<void*>(2 * sizeof(float)));

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, atlas_tex_);
    glUniform1i(u_atlas_, 0);

    const float r = ((spec.fill_rgba >> 24) & 0xFFu) / 255.0f;
    const float g = ((spec.fill_rgba >> 16) & 0xFFu) / 255.0f;
    const float b = ((spec.fill_rgba >> 8) & 0xFFu) / 255.0f;
    const float a = (spec.fill_rgba & 0xFFu) / 255.0f;
    glUniform4f(u_fill_, r, g, b, a);

    // Coverage-MAX blend: the fragment outputs premultiplied (fill*cov, cov), and
    // overlapping glyph quads take the per-channel MAX, so two anti-aliased tails
    // never sum into a white seam (ADR-0036). Factors are ignored under GL_MAX.
    glEnable(GL_BLEND);
    glBlendEquation(GL_MAX);
    glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(verts.size() / 4));
    glBlendEquation(GL_FUNC_ADD);

    glDisableVertexAttribArray(a_pos_);
    glDisableVertexAttribArray(a_uv_);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_BLEND);
    glFinish();

    cache_[key] = e;
    AVF_INFO(TAG, "rendered text \"%.16s\" -> tex %u (%dx%d), %zu glyph(s)",
             spec.content.c_str(), (unsigned)e.tex, e.w, e.h, lay.quads.size());
    return as_frame(e);
}

void TextPass::teardown() noexcept {
    for (auto& [k, e] : cache_) {
        if (e.tex) glDeleteTextures(1, &e.tex);
    }
    cache_.clear();
    if (atlas_tex_) { glDeleteTextures(1, &atlas_tex_); atlas_tex_ = 0; }
    if (vbo_)       { glDeleteBuffers(1, &vbo_);         vbo_ = 0; }
    if (fbo_)       { glDeleteFramebuffers(1, &fbo_);    fbo_ = 0; }
    if (program_)   { glDeleteProgram(program_);         program_ = 0; }
    atlas_.reset();
    face_.reset();
    atlas_glyphs_uploaded_ = -1;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
