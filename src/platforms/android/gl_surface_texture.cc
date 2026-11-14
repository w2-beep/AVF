#include "avf/platforms/android/gl_surface_texture.h"
#include <jni.h>

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include <android/native_window_jni.h>
#include <android/surface_texture_jni.h>

#include "avf/core/logger.h"

namespace avf {
namespace {
const char* const TAG = "avf::android::GLSurfaceTexture";
}  // namespace

namespace android {

bool create_decoder_surface_texture(JNIEnv* env, uint32_t oes_tex,
                                    int32_t width, int32_t height,
                                    DecoderSurfaceTexture& out) {
    if (!env) {
        AVF_ERROR(TAG, "create_decoder_surface_texture: null JNIEnv");
        return false;
    }

    // JNI: new SurfaceTexture(texId).
    jclass cls_st = env->FindClass("android/graphics/SurfaceTexture");
    if (!cls_st) {
        AVF_ERROR(TAG, "FindClass SurfaceTexture failed");
        return false;
    }
    jmethodID ctor_st = env->GetMethodID(cls_st, "<init>", "(I)V");
    if (!ctor_st) {
        AVF_ERROR(TAG, "SurfaceTexture(int) ctor missing");
        return false;
    }
    jobject local_st = env->NewObject(cls_st, ctor_st, static_cast<jint>(oes_tex));
    if (!local_st || env->ExceptionCheck()) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        AVF_ERROR(TAG, "NewObject(SurfaceTexture) failed");
        return false;
    }

    // SurfaceTexture starts with a 1x1 default buffer. Camera2 obtains the
    // stream dimensions from this object when it configures the Surface; an
    // ANativeWindow geometry request does not reliably update that value.
    // Set it on the Java SurfaceTexture before exposing its Surface to any
    // producer, which is the normal Android camera-preview contract.
    if (width > 0 && height > 0) {
        jmethodID set_default_size = env->GetMethodID(
            cls_st, "setDefaultBufferSize", "(II)V");
        if (!set_default_size) {
            AVF_ERROR(TAG, "SurfaceTexture.setDefaultBufferSize missing");
            env->DeleteLocalRef(local_st);
            return false;
        }
        env->CallVoidMethod(local_st, set_default_size,
                            static_cast<jint>(width), static_cast<jint>(height));
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            AVF_ERROR(TAG, "SurfaceTexture.setDefaultBufferSize(%d, %d) failed",
                      width, height);
            env->DeleteLocalRef(local_st);
            return false;
        }
    }

    out.jni_surface_texture_global = env->NewGlobalRef(local_st);
    env->DeleteLocalRef(local_st);
    if (!out.jni_surface_texture_global) {
        AVF_ERROR(TAG, "NewGlobalRef(SurfaceTexture) failed");
        return false;
    }

    // JNI: new Surface(SurfaceTexture).
    jclass cls_surf = env->FindClass("android/view/Surface");
    if (!cls_surf) {
        AVF_ERROR(TAG, "FindClass Surface failed");
        return false;
    }
    jmethodID ctor_surf = env->GetMethodID(cls_surf, "<init>",
                                           "(Landroid/graphics/SurfaceTexture;)V");
    if (!ctor_surf) {
        AVF_ERROR(TAG, "Surface(SurfaceTexture) ctor missing");
        return false;
    }
    jobject local_surf = env->NewObject(
        cls_surf, ctor_surf,
        static_cast<jobject>(out.jni_surface_texture_global));
    if (!local_surf || env->ExceptionCheck()) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        AVF_ERROR(TAG, "NewObject(Surface) failed");
        return false;
    }
    out.jni_surface_global = env->NewGlobalRef(local_surf);
    env->DeleteLocalRef(local_surf);
    if (!out.jni_surface_global) {
        AVF_ERROR(TAG, "NewGlobalRef(Surface) failed");
        return false;
    }

    // ANativeWindow_fromSurface: the codec target. Owned by us.
    out.decoder_window = ANativeWindow_fromSurface(
        env, static_cast<jobject>(out.jni_surface_global));
    if (!out.decoder_window) {
        AVF_ERROR(TAG, "ANativeWindow_fromSurface failed");
        return false;
    }

    // Native handle for per-frame updateTexImage / getTimestamp.
    out.surface_texture = ASurfaceTexture_fromSurfaceTexture(
        env, static_cast<jobject>(out.jni_surface_texture_global));
    if (!out.surface_texture) {
        AVF_ERROR(TAG, "ASurfaceTexture_fromSurfaceTexture failed");
        return false;
    }

    return true;
}

void release_decoder_surface_texture(JNIEnv* env, DecoderSurfaceTexture& st) {
    if (st.surface_texture) {
        ASurfaceTexture_release(st.surface_texture);
        st.surface_texture = nullptr;
    }
    if (st.decoder_window) {
        ANativeWindow_release(static_cast<ANativeWindow*>(st.decoder_window));
        st.decoder_window = nullptr;
    }
    if (env) {
        if (st.jni_surface_global) {
            env->DeleteGlobalRef(static_cast<jobject>(st.jni_surface_global));
        }
        if (st.jni_surface_texture_global) {
            env->DeleteGlobalRef(static_cast<jobject>(st.jni_surface_texture_global));
        }
    }
    // No JVM: can't free global refs cleanly (process is tearing down anyway).
    st.jni_surface_global         = nullptr;
    st.jni_surface_texture_global = nullptr;
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
