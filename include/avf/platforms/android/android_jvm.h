// android_jvm.h — Process-global JavaVM accessor shared by every Android
// element that needs to call into Java (currently: AndroidGLVideoSink for
// SurfaceTexture construction). The application is responsible for handing
// us the JavaVM* exactly once on JNI_OnLoad — avf itself doesn't define a
// JNI entry point, so we can't grab the VM ourselves.
#pragma once

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <jni.h>

namespace avf {
namespace android {

// Idempotent on identical values; second call with a *different* JavaVM*
// returns false (we don't support multi-VM, and Android only ever has one).
bool set_jvm(JavaVM* vm) noexcept;

// Returns the JavaVM previously registered, or nullptr if set_jvm was
// never called. Sinks should treat a null return as a hard failure (we
// can't construct SurfaceTexture without it).
[[nodiscard]] JavaVM* jvm() noexcept;

// RAII helper: attaches the current thread to the JVM in the ctor (if not
// already attached) and detaches in the dtor. Cheap when the thread is
// already attached (one GetEnv probe + no AttachCurrentThread call).
//
// Use it on any avf-internal thread that needs JNIEnv: e.g. the GL sink's
// EGL render thread during one-time SurfaceTexture/Surface construction.
class EnvAttacher {
public:
    EnvAttacher() noexcept;
    ~EnvAttacher();

    EnvAttacher(const EnvAttacher&)            = delete;
    EnvAttacher& operator=(const EnvAttacher&) = delete;

    [[nodiscard]] JNIEnv* env() const noexcept { return env_; }
    [[nodiscard]] bool    ok()  const noexcept { return env_ != nullptr; }

private:
    JNIEnv* env_      = nullptr;
    bool    attached_ = false;
};

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
