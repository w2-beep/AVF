#include "avf/platforms/android/android_jvm.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <atomic>

namespace avf {
namespace android {

namespace {
std::atomic<JavaVM*> g_jvm{nullptr};
}  // namespace

bool set_jvm(JavaVM* vm) noexcept {
    if (!vm) return false;
    JavaVM* expected = nullptr;
    if (g_jvm.compare_exchange_strong(expected, vm,
                                      std::memory_order_acq_rel,
                                      std::memory_order_acquire)) {
        return true;
    }
    // Already set: ok if same VM, fail otherwise.
    return expected == vm;
}

JavaVM* jvm() noexcept {
    return g_jvm.load(std::memory_order_acquire);
}

EnvAttacher::EnvAttacher() noexcept {
    JavaVM* vm = jvm();
    if (!vm) return;
    void* raw = nullptr;
    if (vm->GetEnv(&raw, JNI_VERSION_1_6) == JNI_OK) {
        env_ = static_cast<JNIEnv*>(raw);
        return;
    }
    if (vm->AttachCurrentThread(&env_, nullptr) == JNI_OK) {
        attached_ = true;
    }
}

EnvAttacher::~EnvAttacher() {
    if (!attached_) return;
    JavaVM* vm = jvm();
    if (vm) vm->DetachCurrentThread();
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
