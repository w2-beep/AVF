// Image Pass GL half (CONTEXT.md "Image Clip", ADR-0040). Decodes an Image
// Clip's file (stb_image) into ONE premultiplied-alpha RGBA texture and hands
// it back as a CachedFrame, so it flows through the ordinary Compositor
// Layout/opacity/composite path exactly like a decoded video frame or a Text
// Pass picture — it is NOT first-class on the timeline. The image is the other
// kind of still clip (the Freeze re-decodes one video frame; the Image Clip
// decodes a file), so it rides the same "no decodable source, black placeholder
// overwritten by an injected picture" path in VideoTrack that a Text Clip does.
//
// Caching: render() is keyed by the image `uri`, so a static Image Clip decodes
// + uploads ONCE and every later frame is a map lookup. GL textures are owned
// here and freed in teardown(); the owning Compositor must call render()/
// teardown() with a GL context current that SHARES with the display sink (so
// the output texture is sampleable by the composite FBO and the sink without a
// copy), identical to the Text Pass contract.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <GLES3/gl3.h>

#include <cstddef>
#include <list>
#include <string>
#include <unordered_map>

#include "avf/api/editor.h"  // ImageSpec
#include "avf/platforms/android/video_track_source.h"  // CachedFrame

namespace avf {
namespace android {

class ImagePass {
public:
    ImagePass() = default;
    ~ImagePass();

    ImagePass(const ImagePass&)            = delete;
    ImagePass& operator=(const ImagePass&) = delete;

    // Decode `spec.uri` into a premultiplied RGBA texture (cached by uri) and
    // return a CachedFrame whose `.texture` is owned by this ImagePass (kept
    // alive in its cache). Requires a shared GL context current. `.texture == 0`
    // on an empty uri, a decode failure, or any GL failure (the Compositor then
    // leaves the track's black placeholder). The returned frame's base_rect is
    // the full texture, so the Compositor fits the whole image into Layout like
    // a video frame.
    CachedFrame render(const ImageSpec& spec);

    // Free every GL object. Call with the shared context current (Compositor
    // teardown), before the context is destroyed.
    void teardown() noexcept;

private:
    struct Entry {
        GLuint tex = 0;
        int    w   = 0;
        int    h   = 0;
        // Position of this uri in lru_ (front = most-recently used); lets a cache
        // hit splice to front in O(1) and bounds the texture pool below.
        std::list<std::string>::iterator lru_it{};
    };

    CachedFrame as_frame(const Entry& e) const;

    // uri -> decoded+uploaded texture (each image decodes once), bounded by an
    // LRU so a project cycling through many photos can't leak textures to OOM.
    // Decoded stills are large (up to GL_MAX_TEXTURE_SIZE² RGBA), so the cap is
    // small; it only needs to exceed the number of images visible at once.
    std::unordered_map<std::string, Entry> cache_;
    std::list<std::string>                 lru_;  // front = MRU, back = evict next
    static constexpr std::size_t           kMaxCacheEntries = 8;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
