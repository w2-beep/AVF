// Image Pass GL half (CONTEXT "Image Clip"). See image_pass.h.
#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include "avf/platforms/android/image_pass.h"

#include <cstdint>
#include <vector>

#include "avf/core/logger.h"

#define STB_IMAGE_IMPLEMENTATION
// Only the still-image formats a phone gallery hands us; keeps the implementation
// (and binary) small and avoids stb's HDR/PSD/etc paths we never feed it.
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#define STBI_ONLY_GIF
#include "stb_image.h"

namespace avf {
namespace android {

namespace {
constexpr const char* TAG = "ImagePass";

// Premultiply straight RGBA8 in place (alpha-weight RGB). Opaque images (a==255)
// are unchanged; PNGs with transparency become premultiplied so the Compositor's
// "over" blend composes them correctly against lower tracks, matching the Text
// Pass output contract.
void premultiply_rgba(unsigned char* px, int w, int h) {
    const int64_t n = static_cast<int64_t>(w) * h;
    for (int64_t i = 0; i < n; ++i) {
        unsigned char* p = px + i * 4;
        const unsigned a = p[3];
        if (a == 255) continue;
        p[0] = static_cast<unsigned char>((p[0] * a + 127) / 255);
        p[1] = static_cast<unsigned char>((p[1] * a + 127) / 255);
        p[2] = static_cast<unsigned char>((p[2] * a + 127) / 255);
    }
}

// Halve an RGBA8 image with a 2x2 box average. Used to bring oversized photos
// (a 4032x3024 phone capture) under GL_MAX_TEXTURE_SIZE before upload; a couple
// of halvings is plenty and cheap, and the Compositor's Layout fit hides the
// minor resolution loss (preview-quality stills).
std::vector<unsigned char> halve_rgba(const unsigned char* src, int w, int h,
                                      int& out_w, int& out_h) {
    out_w = w > 1 ? w / 2 : 1;
    out_h = h > 1 ? h / 2 : 1;
    std::vector<unsigned char> dst(static_cast<size_t>(out_w) * out_h * 4);
    for (int y = 0; y < out_h; ++y) {
        const int sy0 = y * 2;
        const int sy1 = (sy0 + 1 < h) ? sy0 + 1 : sy0;
        for (int x = 0; x < out_w; ++x) {
            const int sx0 = x * 2;
            const int sx1 = (sx0 + 1 < w) ? sx0 + 1 : sx0;
            const unsigned char* a = src + (static_cast<size_t>(sy0) * w + sx0) * 4;
            const unsigned char* b = src + (static_cast<size_t>(sy0) * w + sx1) * 4;
            const unsigned char* c = src + (static_cast<size_t>(sy1) * w + sx0) * 4;
            const unsigned char* d = src + (static_cast<size_t>(sy1) * w + sx1) * 4;
            unsigned char* o = dst.data() + (static_cast<size_t>(y) * out_w + x) * 4;
            for (int k = 0; k < 4; ++k) {
                o[k] = static_cast<unsigned char>((a[k] + b[k] + c[k] + d[k] + 2) / 4);
            }
        }
    }
    return dst;
}
}  // namespace

ImagePass::~ImagePass() {
    // GL textures must be freed with the shared context current (teardown());
    // by the time the dtor runs there is no context, so do nothing here.
    cache_.clear();
}

CachedFrame ImagePass::as_frame(const Entry& e) const {
    CachedFrame f;
    f.texture = e.tex;
    f.width   = e.w;
    f.height  = e.h;
    // Texture owned by this ImagePass's cache (alive for the Compositor's
    // lifetime); the lease only carries the handle (share_ctx null ⇒ its deleter
    // frees the struct, not the GL texture — teardown() owns that), matching the
    // VideoTrackSource / TextPass contract.
    f.texture_lease = std::make_shared<TextureLease>(e.tex, 0);
    f.base_rect_x = 0.0f;
    f.base_rect_y = 0.0f;
    f.base_rect_w = static_cast<float>(e.w);
    f.base_rect_h = static_cast<float>(e.h);
    return f;
}

CachedFrame ImagePass::render(const ImageSpec& spec) {
    CachedFrame empty;
    if (spec.uri.empty()) return empty;

    if (auto it = cache_.find(spec.uri); it != cache_.end()) {
        return as_frame(it->second);
    }

    // stb decodes top-row-first; GL texture origin is bottom-left and the
    // Compositor samples with the same convention as Text Pass / decoded video
    // (which originate bottom-up), so flip on load to avoid an upside-down image.
    stbi_set_flip_vertically_on_load(1);
    int w = 0, h = 0, comp = 0;
    unsigned char* pixels = stbi_load(spec.uri.c_str(), &w, &h, &comp, 4);
    (void)comp;  // forced to RGBA(4); original channel count is unused
    if (!pixels || w <= 0 || h <= 0) {
        AVF_WARN(TAG, "decode failed: %s (%s)", spec.uri.c_str(),
                 stbi_failure_reason() ? stbi_failure_reason() : "unknown");
        if (pixels) stbi_image_free(pixels);
        return empty;
    }

    premultiply_rgba(pixels, w, h);

    // Downscale until both dimensions fit GL_MAX_TEXTURE_SIZE (some devices cap
    // at 4096; a modern phone photo can exceed that on the long edge).
    GLint max_tex = 4096;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_tex);
    if (max_tex < 1) max_tex = 4096;
    std::vector<unsigned char> scaled;
    const unsigned char* upload = pixels;
    while (w > max_tex || h > max_tex) {
        int nw = 0, nh = 0;
        scaled = halve_rgba(upload, w, h, nw, nh);
        upload = scaled.data();
        w = nw;
        h = nh;
    }

    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, upload);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    // Ensure the upload is committed before this texture is sampled by the
    // Compositor (matches TextPass::render). Without it a just-uploaded texture
    // can sample empty/black on first composite.
    glFinish();

    stbi_image_free(pixels);

    if (glGetError() != GL_NO_ERROR || tex == 0) {
        AVF_WARN(TAG, "GL upload failed: %s", spec.uri.c_str());
        if (tex) glDeleteTextures(1, &tex);
        return empty;
    }

    Entry e{tex, w, h};
    cache_.emplace(spec.uri, e);
    AVF_INFO(TAG, "image \"%s\" -> tex %u (%dx%d)", spec.uri.c_str(), tex, w, h);
    return as_frame(e);
}

void ImagePass::teardown() noexcept {
    for (auto& [uri, e] : cache_) {
        if (e.tex) glDeleteTextures(1, &e.tex);
    }
    cache_.clear();
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
