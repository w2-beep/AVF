// Image Pass GL half (CONTEXT "Image Clip"). See image_pass.h.
#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include "avf/platforms/android/image_pass.h"

#include <cstdint>
#include <vector>

#include "avf/core/image_rgba_ops.h"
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
        // Touch: move to MRU front so the LRU cap evicts truly cold images.
        lru_.splice(lru_.begin(), lru_, it->second.lru_it);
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

    premultiply_rgba8_inplace(pixels, w, h);

    // Downscale until both dimensions fit GL_MAX_TEXTURE_SIZE (some devices cap
    // at 4096; a modern phone photo can exceed that on the long edge).
    GLint max_tex = 4096;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_tex);
    if (max_tex < 1) max_tex = 4096;
    std::vector<unsigned char> scaled;
    const unsigned char* upload = pixels;
    while (w > max_tex || h > max_tex) {
        int nw = 0, nh = 0;
        scaled = halve_rgba8_box(upload, w, h, nw, nh);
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

    lru_.push_front(spec.uri);
    Entry e{tex, w, h, lru_.begin()};
    cache_[spec.uri] = e;
    AVF_INFO(TAG, "image \"%s\" -> tex %u (%dx%d)", spec.uri.c_str(), tex, w, h);
    // Bound the texture pool (LRU): evict the coldest images beyond the cap. The
    // just-inserted uri is at the front, so it (and any on-screen image, freshly
    // touched above) is never the victim.
    while (cache_.size() > kMaxCacheEntries && !lru_.empty()) {
        const std::string victim = lru_.back();
        lru_.pop_back();
        if (auto vit = cache_.find(victim); vit != cache_.end()) {
            if (vit->second.tex) glDeleteTextures(1, &vit->second.tex);
            cache_.erase(vit);
        }
    }
    return as_frame(e);
}

void ImagePass::teardown() noexcept {
    for (auto& [uri, e] : cache_) {
        if (e.tex) glDeleteTextures(1, &e.tex);
    }
    cache_.clear();
    lru_.clear();
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
