#include "avf/platforms/android/plugin.h"

#if defined(__ANDROID__) || defined(AVF_ANDROID)

#include "avf/platforms/android/android_audio_decoder.h"
#include "avf/platforms/android/android_audio_encoder.h"
#include "avf/platforms/android/android_audio_sink.h"
#include "avf/platforms/android/android_audio_src.h"
#include "avf/platforms/android/android_camera_src.h"
#include "avf/platforms/android/android_gl_video_sink.h"
#include "avf/platforms/android/android_video_decoder.h"
#include "avf/platforms/android/android_video_encoder.h"
#include "avf/platforms/android/android_video_sink.h"
#include "avf/platforms/ffmpeg/plugin.h"
#include "avf/system/registry.h"

namespace avf {
namespace android {

namespace {

template <typename T>
ElementFactoryFn make_factory() {
    return [](std::string instance_name) -> ElementPtr {
        return std::make_shared<T>(std::move(instance_name));
    };
}

void try_register(const char* name, const char* klass, const char* desc,
                  ElementFactoryFn fn) {
    ElementFactoryEntry entry{name, klass, desc, std::move(fn)};
    (void)Registry::instance().register_element_factory(std::move(entry));
}

}  // namespace

Result<void> register_all_factories() {
    try_register("android.videodecoder", "Codec/Decoder/Video",
                 "Hardware video decoder via MediaCodec",
                 make_factory<AndroidVideoDecoder>());
    try_register("android.audiodecoder", "Codec/Decoder/Audio",
                 "Hardware audio decoder via MediaCodec",
                 make_factory<AndroidAudioDecoder>());
    try_register("android.videoencoder", "Codec/Encoder/Video",
                 "Hardware video encoder via MediaCodec",
                 make_factory<AndroidVideoEncoder>());
    try_register("android.audioencoder", "Codec/Encoder/Audio",
                 "Hardware audio encoder via MediaCodec (AAC)",
                 make_factory<AndroidAudioEncoder>());
    try_register("android.videosink",    "Sink/Video",
                 "Surface-output video sink",
                 make_factory<AndroidVideoSink>());
    try_register("android.glvideosink",  "Sink/Video",
                 "EGL/GLES3 video sink with effects (API 28+)",
                 make_factory<AndroidGLVideoSink>());
    try_register("android.audiosink",    "Sink/Audio",
                 "Oboe audio sink (low latency)",
                 make_factory<AndroidAudioSink>());
    try_register("android.audiosrc",     "Source/Audio",
                 "Oboe microphone capture",
                 make_factory<AndroidAudioSrc>());
    try_register("android.camerasrc",    "Source/Video",
                 "Camera2 NDK source",
                 make_factory<AndroidCameraSrc>());

    // FFmpeg-backed elements (demuxer, ...) — also available on Android.
    (void)::avf::ffmpeg::register_all_factories();
    return ok();
}

}  // namespace android
}  // namespace avf

#endif  // __ANDROID__
