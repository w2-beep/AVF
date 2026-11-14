# Android-only platform sources. Skipped on non-Android builds.
if(NOT ANDROID)
    message(STATUS "AVF: skipping Android platform sources (not Android target)")
    return()
endif()

# -------- Oboe (audio runtime) --------
# Two options:
#   1. find_package(oboe REQUIRED) — if the app already provides Oboe.
#   2. FetchContent — pulled from upstream on first configure.
option(AVF_ANDROID_FETCH_OBOE "Fetch Google Oboe via FetchContent" ON)

if(AVF_ANDROID_FETCH_OBOE)
    include(FetchContent)
    FetchContent_Declare(oboe
        GIT_REPOSITORY https://github.com/google/oboe.git
        GIT_TAG        1.9.0)
    FetchContent_MakeAvailable(oboe)
else()
    find_package(oboe REQUIRED CONFIG)
endif()

# -------- Signalsmith Stretch (time-stretch / pitch, header-only) --------
# Variable-speed playback / export uses Signalsmith Stretch (MIT), which in turn
# pulls in its DSP dependency Signalsmith Linear. Both ship pure header-only
# INTERFACE libraries, but their own CMakeLists declare
# cmake_minimum_required(3.24) while the NDK ships CMake 3.22 — so we *download*
# the sources (FetchContent_Populate, no add_subdirectory) and wire the include
# dirs into our own INTERFACE target, dodging the version floor entirely. The
# include dirs are marked SYSTEM so the headers' warnings don't trip avf-core's
# -Wall -Wextra -Wpedantic.
include(FetchContent)
FetchContent_Declare(signalsmith_stretch
    GIT_REPOSITORY https://github.com/Signalsmith-Audio/signalsmith-stretch.git
    GIT_TAG        57b93f4e9206a089a45387eaa39bdc9f310d3308)
FetchContent_Declare(signalsmith_linear
    GIT_REPOSITORY https://github.com/Signalsmith-Audio/linear.git
    GIT_TAG        0.3.1
    GIT_SHALLOW    ON)
FetchContent_GetProperties(signalsmith_stretch)
if(NOT signalsmith_stretch_POPULATED)
    FetchContent_Populate(signalsmith_stretch)
endif()
FetchContent_GetProperties(signalsmith_linear)
if(NOT signalsmith_linear_POPULATED)
    FetchContent_Populate(signalsmith_linear)
endif()
add_library(avf_signalsmith_stretch INTERFACE)
target_include_directories(avf_signalsmith_stretch SYSTEM INTERFACE
    ${signalsmith_stretch_SOURCE_DIR}/include
    ${signalsmith_linear_SOURCE_DIR}/include)

# -------- FFmpeg (prebuilt static) --------
# Use ${avf_SOURCE_DIR}/${avf_BINARY_DIR} (set by avf's project() call) rather
# than ${CMAKE_SOURCE_DIR}/${CMAKE_BINARY_DIR}, so this works whether avf is
# the top-level project OR included via add_subdirectory() from a parent
# project (e.g. the Android demo).
add_subdirectory(${avf_SOURCE_DIR}/thirdparty/ffmpeg
                 ${avf_BINARY_DIR}/thirdparty/ffmpeg)

# -------- FFmpeg-based elements (FfmpegDemux, ...) --------
add_subdirectory(${avf_SOURCE_DIR}/src/platforms/ffmpeg
                 ${avf_BINARY_DIR}/src/platforms/ffmpeg)

add_subdirectory(${avf_SOURCE_DIR}/thirdparty/litert
                 ${avf_BINARY_DIR}/thirdparty/litert)

# -------- Android-specific NDK libs --------
find_library(LOG_LIB           log)
find_library(ANDROID_LIB       android)        # for ANativeWindow
find_library(MEDIANDK_LIB      mediandk)       # for AMediaCodec, AImageReader
find_library(CAMERA2NDK_LIB    camera2ndk)
find_library(EGL_LIB           EGL)
find_library(GLES3_LIB         GLESv3)
# nativewindow ships ASurfaceTexture_* symbols (API 28+); required by
# AndroidGLVideoSink. Build will fail at link time on older platform levels
# even if the source compiles, which is the intended behaviour — the GL
# sink is gated behind API 28 on purpose.
find_library(NATIVEWINDOW_LIB  nativewindow)

# -------- Sources --------
set(AVF_ANDROID_SOURCES
    android_audio_clock.cc
    android_audio_sink.cc
    android_audio_decoder.cc
    android_audio_src.cc
    android_gl_video_sink.cc
    gl_util.cc
    gl_surface_texture.cc
    android_jvm.cc
    android_video_decoder.cc
    android_video_frame_meta.cc
    android_video_sink.cc
    video_track_source.cc
    scrub_cache.cc
    video_track.cc
    video_track_pump.cc
    filmstrip_renderer.cc
    text_pass.cc
    image_pass.cc
    compositor.cc
    audio_track_source.cc
    audio_track.cc
    audio_stretch.cc
    mixer.cc
    android_video_encoder.cc
    android_audio_encoder.cc
    android_camera_src.cc
    capture_render_stage.cc
    gl_effect_chain.cc
    encode_sink.cc
    export_session.cc
    reverse_materialize.cc
    gpu_tflite_model.cc
    face_landmark_detector.cc
    face_detector.cc
    plugin.cc)

list(TRANSFORM AVF_ANDROID_SOURCES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")

target_sources(avf-core PRIVATE ${AVF_ANDROID_SOURCES})

target_compile_definitions(avf-core PUBLIC
    AVF_ANDROID
    AVF_ANDROID_LOG_ENABLED)

# Oboe via FetchContent exposes a plain `oboe` target; users that bring their
# own Oboe via find_package(Config) get the `oboe::oboe` namespaced alias.
if(TARGET oboe::oboe)
    set(_avf_oboe_target oboe::oboe)
else()
    set(_avf_oboe_target oboe)
endif()

# Header-only time-stretch; PRIVATE because it's only used inside avf-core's
# audio_stretch.cc and not exposed through any public avf header.
target_link_libraries(avf-core PRIVATE avf_signalsmith_stretch)

# Header-only image decoder (stb_image, public domain). PRIVATE + SYSTEM:
# only image_pass.cc compiles STB_IMAGE_IMPLEMENTATION, and stb's headers
# would otherwise trip avf-core's -Wall -Wextra -Wpedantic.
target_include_directories(avf-core SYSTEM PRIVATE
    ${avf_SOURCE_DIR}/thirdparty/stb)

target_link_libraries(avf-core PUBLIC
    ${_avf_oboe_target}
    ffmpeg::all
    litert::all
    ${LOG_LIB}
    ${ANDROID_LIB}
    ${MEDIANDK_LIB}
    ${CAMERA2NDK_LIB}
    ${EGL_LIB}
    ${GLES3_LIB}
    ${NATIVEWINDOW_LIB})

message(STATUS "AVF: Android backend enabled (Oboe + MediaCodec + Camera2)")
