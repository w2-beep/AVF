# FFmpeg static libraries shipped as prebuilt binaries.
#
# Currently only Android arm64-v8a is bundled. Linker order matters: the
# downstream link line for ffmpeg::all must list avformat -> avcodec -> the
# rest, which is what the INTERFACE_LINK_LIBRARIES below produces when
# transitively expanded.
#
# Version: FFmpeg 8.0 (LIBAVCODEC_VERSION_MAJOR=62), built from source via
#          thirdparty/ffmpeg/build_android.sh against NDK r27.
#
# Public targets:
#   ffmpeg::avutil
#   ffmpeg::avcodec
#   ffmpeg::avformat
#   ffmpeg::avfilter
#   ffmpeg::avdevice
#   ffmpeg::swresample
#   ffmpeg::swscale
#   ffmpeg::all          — convenience alias linking the seven libs together.

# Resolve the lib directory for the current ABI. Extend the if-ladder as
# additional ABIs are added under android/<abi>/.
if(ANDROID)
    if(ANDROID_ABI STREQUAL "arm64-v8a")
        set(_avf_ffmpeg_lib_dir "${CMAKE_CURRENT_SOURCE_DIR}/android/arm64-v8a/lib")
    else()
        message(FATAL_ERROR
            "AVF: no prebuilt FFmpeg for ANDROID_ABI=${ANDROID_ABI} "
            "(only arm64-v8a is bundled).")
    endif()
else()
    message(FATAL_ERROR
        "AVF: ffmpeg prebuilt is currently only provided for Android.")
endif()

set(_avf_ffmpeg_include_dir "${CMAKE_CURRENT_SOURCE_DIR}/include")

# Each FFmpeg library has internal dependencies; declare them so consumers do
# not need to know the order. The chain mirrors what `pkg-config --libs
# libavformat libavcodec ...` would emit.
function(_avf_ffmpeg_add_lib NAME)
    set(_target "ffmpeg::${NAME}")
    set(_artifact "${_avf_ffmpeg_lib_dir}/lib${NAME}.a")
    if(NOT EXISTS "${_artifact}")
        message(FATAL_ERROR "AVF: missing prebuilt ${_artifact}")
    endif()
    add_library(${_target} STATIC IMPORTED GLOBAL)
    set_target_properties(${_target} PROPERTIES
        IMPORTED_LOCATION             "${_artifact}"
        INTERFACE_INCLUDE_DIRECTORIES "${_avf_ffmpeg_include_dir}")
endfunction()

_avf_ffmpeg_add_lib(avutil)
_avf_ffmpeg_add_lib(swresample)
_avf_ffmpeg_add_lib(swscale)
_avf_ffmpeg_add_lib(avcodec)
_avf_ffmpeg_add_lib(avformat)
_avf_ffmpeg_add_lib(avfilter)
_avf_ffmpeg_add_lib(avdevice)

# Internal dependency wiring (downstream -> upstream).
set_property(TARGET ffmpeg::swresample
             APPEND PROPERTY INTERFACE_LINK_LIBRARIES ffmpeg::avutil)
set_property(TARGET ffmpeg::swscale
             APPEND PROPERTY INTERFACE_LINK_LIBRARIES ffmpeg::avutil)
set_property(TARGET ffmpeg::avcodec
             APPEND PROPERTY INTERFACE_LINK_LIBRARIES
                 ffmpeg::swresample ffmpeg::avutil)
set_property(TARGET ffmpeg::avformat
             APPEND PROPERTY INTERFACE_LINK_LIBRARIES
                 ffmpeg::avcodec ffmpeg::avutil)
set_property(TARGET ffmpeg::avfilter
             APPEND PROPERTY INTERFACE_LINK_LIBRARIES
                 ffmpeg::avformat ffmpeg::avcodec ffmpeg::swresample
                 ffmpeg::swscale ffmpeg::avutil)
set_property(TARGET ffmpeg::avdevice
             APPEND PROPERTY INTERFACE_LINK_LIBRARIES
                 ffmpeg::avfilter ffmpeg::avformat ffmpeg::avcodec
                 ffmpeg::swresample ffmpeg::swscale ffmpeg::avutil)

# Convenience aggregate: links every prebuilt library at once.
add_library(ffmpeg::all INTERFACE IMPORTED GLOBAL)
target_link_libraries(ffmpeg::all INTERFACE
    ffmpeg::avdevice
    ffmpeg::avfilter
    ffmpeg::avformat
    ffmpeg::avcodec
    ffmpeg::swresample
    ffmpeg::swscale
    ffmpeg::avutil)

# On Android FFmpeg references a handful of system libs (libm, libz). They
# are part of the NDK sysroot but link order makes them explicit here so the
# user does not have to know.
if(ANDROID)
    target_link_libraries(ffmpeg::all INTERFACE m z)
endif()

message(STATUS "AVF: prebuilt FFmpeg available (Android ${ANDROID_ABI}, ffmpeg 8.0)")
