// gl_surface_texture.h — shared SurfaceTexture-bundle construction for the
// MediaCodec decode→GL path.
//
// MediaCodec writes decoded frames into an android.graphics.SurfaceTexture,
// which binds to a GL_TEXTURE_EXTERNAL_OES texture. Building that bundle (the
// Java SurfaceTexture + Surface, the native ASurfaceTexture handle, and the
// ANativeWindow the codec targets) is fiddly JNI that both AndroidGLVideoSink
// (display path) and VideoTrackSource (headless decode→cache path) need verbatim.
//
// Requires a current JNIEnv (use avf::android::EnvAttacher) and an already-
// generated OES texture name owned by the caller's current GL context.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <cstdint>

#include <jni.h>

#include "avf/platforms/android/types.h"

struct ASurfaceTexture;

namespace avf {
namespace android {

// Owns nothing by itself — just the handles. Release with
// release_decoder_surface_texture(). The two jobject fields are JNI GlobalRefs.
struct DecoderSurfaceTexture {
    void*              jni_surface_texture_global = nullptr;  // jobject (SurfaceTexture)
    void*              jni_surface_global         = nullptr;  // jobject (Surface)
    ASurfaceTexture*   surface_texture            = nullptr;
    NativeWindowHandle decoder_window             = nullptr;  // ANativeWindow* the codec targets
};

// Creates `new SurfaceTexture(oes_tex)` → `new Surface(st)` →
// ANativeWindow_fromSurface → ASurfaceTexture_fromSurfaceTexture, and (when
// width>0 && height>0) sets the producer buffer geometry so the codec writes
// at the right resolution. On failure returns false with `out` partially
// filled; the caller should call release_decoder_surface_texture(env, out).
bool create_decoder_surface_texture(JNIEnv* env, uint32_t oes_tex,
                                    int32_t width, int32_t height,
                                    DecoderSurfaceTexture& out);

// Releases native handles then JNI global refs (order: ASurfaceTexture,
// ANativeWindow, Surface ref, SurfaceTexture ref). Safe on partially-filled or
// already-released bundles. A null env skips the GlobalRef deletes (process
// teardown with no JVM); the fields are still nulled.
void release_decoder_surface_texture(JNIEnv* env, DecoderSurfaceTexture& st);

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
