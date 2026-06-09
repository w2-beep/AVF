// plugin.h — single public entry point for the Android backend. Applications
// or the AVF Player facade call `register_all_factories()` once at startup;
// the function registers every Android element under canonical names.
//
// Registered factory names:
//   "android.videodecoder"   -> AndroidVideoDecoder
//   "android.audiodecoder"   -> AndroidAudioDecoder
//   "android.videoencoder"   -> AndroidVideoEncoder
//   "android.videosink"      -> AndroidVideoSink
//   "android.glvideosink"    -> AndroidGLVideoSink (API 28+, EGL/GLES3 + effects)
//   "android.audiosink"      -> AndroidAudioSink
//   "android.audiosrc"       -> AndroidAudioSrc
//   "android.camerasrc"      -> AndroidCameraSrc
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include "avf/core/result.h"

namespace avf {
namespace android {

// Registers all Android-platform element factories into the global Registry.
// Idempotent: calling more than once is a no-op (registry rejects duplicates).
Result<void> register_all_factories();

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
