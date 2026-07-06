# FFmpeg-based elements (demuxer, future muxer/sw-decoder/sw-encoder).
#
# These sources are compiled only when the AVF build links against FFmpeg.
# Today the prebuilt FFmpeg ships only for Android (arm64-v8a), so we gate on
# the `ffmpeg::all` target being present.
if(NOT TARGET ffmpeg::all)
    message(STATUS "AVF: skipping FFmpeg-based elements (ffmpeg::all not available)")
    return()
endif()

set(AVF_FFMPEG_SOURCES
    ffmpeg_demux.cc
    ffmpeg_audio_decoder.cc
    ffmpeg_mux_sink.cc
    plugin.cc)

list(TRANSFORM AVF_FFMPEG_SOURCES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")

target_sources(avf-core PRIVATE ${AVF_FFMPEG_SOURCES})
target_link_libraries(avf-core PUBLIC ffmpeg::all)
target_compile_definitions(avf-core PUBLIC AVF_HAS_FFMPEG)

message(STATUS "AVF: FFmpeg elements enabled (FfmpegDemux, FfmpegAudioDecoder)")
