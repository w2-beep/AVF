// types.h — common forward declarations and macros for the Android backend.
// Only meant to be included on ANDROID builds.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <cstdint>

// Forward-declare opaque handles so most headers don't need to pull NDK in.
struct ANativeWindow;
struct AMediaCodec;
struct AMediaFormat;
struct AImageReader;
struct AImage;
struct ACameraManager;
struct ACameraDevice;
struct ACameraCaptureSession;
struct ACaptureSessionOutputContainer;
struct ACaptureSessionOutput;
struct ACaptureRequest;
struct ACameraOutputTarget;

namespace avf {
namespace android {

// Surface handle (refcounted by NDK; we treat as opaque pointer).
using NativeWindowHandle = ANativeWindow*;

}  // namespace android
}  // namespace avf

// Lightweight log helpers (only included where android/log.h is available).
#ifdef AVF_ANDROID_LOG_ENABLED
    #include <android/log.h>
    #define AVF_ANDROID_TAG "avf"
    #define AVF_ALOGD(...) __android_log_print(ANDROID_LOG_DEBUG, AVF_ANDROID_TAG, __VA_ARGS__)
    #define AVF_ALOGI(...) __android_log_print(ANDROID_LOG_INFO,  AVF_ANDROID_TAG, __VA_ARGS__)
    #define AVF_ALOGW(...) __android_log_print(ANDROID_LOG_WARN,  AVF_ANDROID_TAG, __VA_ARGS__)
    #define AVF_ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, AVF_ANDROID_TAG, __VA_ARGS__)
#else
    #define AVF_ALOGD(...) ((void)0)
    #define AVF_ALOGI(...) ((void)0)
    #define AVF_ALOGW(...) ((void)0)
    #define AVF_ALOGE(...) ((void)0)
#endif

#endif  // __ANDROID__
