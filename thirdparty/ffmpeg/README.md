# FFmpeg prebuilt

Static libraries imported from `autel-rtc-sdk/thirdparty/prebuild/`. Used by
the Android backend for demux/mux (`AMediaExtractor`/`AMediaMuxer` cover a
subset only — FFmpeg covers MPEG-TS, FLV, RTP, etc.) and for software codec
fallbacks when MediaCodec is unavailable.

| Library      | Purpose                                          |
|--------------|--------------------------------------------------|
| libavutil    | Common types: AVFrame, AVPacket, AVRational      |
| libavcodec   | Encoders / decoders (S/W fallback for H.264/265) |
| libavformat  | Containers (mp4, flv, mpegts, rtp, ...)          |
| libavfilter  | Filter graph (scale, format conversion, mix)     |
| libavdevice  | Capture devices (mostly desktop; rarely needed)  |
| libswresample| Audio resampling / channel mixing                |
| libswscale   | Video pixel format / scale conversion            |

## Versions

- FFmpeg 7.x (LIBAVCODEC_VERSION_MAJOR = 61)
- Source: `autel-rtc-sdk/thirdparty/prebuild`

## ABIs

- Android arm64-v8a only. To add armeabi-v7a / x86_64 etc., copy the matching
  `.a` files into `android/<abi>/lib/` and extend the if-ladder in
  `CMakeLists.txt`.

## Linkage

```cmake
target_link_libraries(my-target PRIVATE ffmpeg::all)         # all of them
target_link_libraries(my-target PRIVATE ffmpeg::avformat)    # just one (deps auto)
```

The CMake targets carry `INTERFACE_INCLUDE_DIRECTORIES`, so consumers do not
need to add `-I` flags manually.

## Why static, not shared?

The upstream Autel build ships only `.a` archives. Static linking on Android
also avoids ABI/LIBC mismatch between the host app and the SDK.
