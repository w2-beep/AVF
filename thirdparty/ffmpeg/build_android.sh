#!/usr/bin/env bash
# Build FFmpeg 8.0 static libraries for Android arm64-v8a and install them
# into avf/thirdparty/ffmpeg/android/arm64-v8a/{lib,include}.
#
# Usage:
#   FFMPEG_SRC=/path/to/ffmpeg-8.0 \
#   ANDROID_NDK=/path/to/ndk \
#   bash avf/thirdparty/ffmpeg/build_android.sh
#
# Or rely on the defaults below.
#
# Configure profile is geared toward "play arbitrary local/remote media in
# avf": all common demuxers + parsers + bitstream filters + a subset of
# decoders. Encoders/muxers are stripped — avf does its own encoding via
# MediaCodec.
#
# Resulting artifacts:
#   <out>/include/lib{av*,swresample,swscale}/*.h
#   <out>/lib/lib{avformat,avcodec,avutil,avfilter,swresample,swscale}.a
set -euo pipefail

# --- inputs -----------------------------------------------------------------
FFMPEG_SRC=${FFMPEG_SRC:-/Users/dechang.xiao/dechang_code/ffmpeg-8.0}
ANDROID_NDK=${ANDROID_NDK:-$HOME/Library/Android/sdk/ndk/27.1.12297006}
API_LEVEL=${API_LEVEL:-28}
ABI=arm64-v8a
HOST_TAG=${HOST_TAG:-darwin-x86_64}

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
OUT_DIR="${SCRIPT_DIR}/android/${ABI}"

# --- sanity checks ----------------------------------------------------------
[[ -x "$FFMPEG_SRC/configure" ]] || {
    echo "FFMPEG_SRC=$FFMPEG_SRC has no configure script" >&2; exit 1; }
[[ -d "$ANDROID_NDK" ]] || {
    echo "ANDROID_NDK=$ANDROID_NDK does not exist" >&2; exit 1; }

TOOLCHAIN="$ANDROID_NDK/toolchains/llvm/prebuilt/$HOST_TAG"
[[ -d "$TOOLCHAIN" ]] || {
    echo "toolchain not found: $TOOLCHAIN" >&2; exit 1; }

# --- arch-specific toolchain wiring -----------------------------------------
TARGET_TRIPLE=aarch64-linux-android
CC_BIN="$TOOLCHAIN/bin/${TARGET_TRIPLE}${API_LEVEL}-clang"
CXX_BIN="$TOOLCHAIN/bin/${TARGET_TRIPLE}${API_LEVEL}-clang++"
AR_BIN="$TOOLCHAIN/bin/llvm-ar"
RANLIB_BIN="$TOOLCHAIN/bin/llvm-ranlib"
NM_BIN="$TOOLCHAIN/bin/llvm-nm"
STRIP_BIN="$TOOLCHAIN/bin/llvm-strip"

for f in "$CC_BIN" "$CXX_BIN" "$AR_BIN" "$RANLIB_BIN"; do
    [[ -x "$f" ]] || { echo "missing tool: $f" >&2; exit 1; }
done

# --- build directory (out-of-tree) ------------------------------------------
BUILD_DIR=$(mktemp -d -t avf-ffmpeg-XXXX)
trap 'rm -rf "$BUILD_DIR"' EXIT

PREFIX="$BUILD_DIR/prefix"
mkdir -p "$PREFIX"

echo "FFmpeg src   : $FFMPEG_SRC"
echo "NDK          : $ANDROID_NDK ($HOST_TAG)"
echo "API level    : $API_LEVEL"
echo "ABI          : $ABI"
echo "Build dir    : $BUILD_DIR"
echo "Install pfx  : $PREFIX"
echo "Final output : $OUT_DIR"
echo

cd "$BUILD_DIR"

# Feature flags:
#   --disable-programs        no ffmpeg/ffprobe/ffplay binaries
#   --disable-doc             skip man/html
#   --disable-everything      start from a blank slate, then add what we need
#   --enable-{decoder,demuxer,parser,bsf,protocol}  Carefully pick the small
#       set we actually use locally. If you need more codecs later, just add.
#   --enable-jni              required for some Android-aware bits (mediacodec)
#   --enable-mediacodec       Android HW path
"$FFMPEG_SRC/configure" \
    --prefix="$PREFIX" \
    --target-os=android \
    --arch=aarch64 \
    --cpu=armv8-a \
    --enable-cross-compile \
    --sysroot="$TOOLCHAIN/sysroot" \
    --cross-prefix="$TOOLCHAIN/bin/llvm-" \
    --cc="$CC_BIN" \
    --cxx="$CXX_BIN" \
    --ar="$AR_BIN" \
    --ranlib="$RANLIB_BIN" \
    --nm="$NM_BIN" \
    --strip="$STRIP_BIN" \
    --extra-cflags="-fPIC -O2 -DANDROID -D__ANDROID_API__=$API_LEVEL -fvisibility=hidden" \
    --extra-ldflags="" \
    --enable-static \
    --disable-shared \
    --enable-pic \
    --disable-programs \
    --disable-doc \
    --disable-htmlpages \
    --disable-manpages \
    --disable-podpages \
    --disable-txtpages \
    --disable-debug \
    --disable-symver \
    --disable-everything \
    --enable-avformat \
    --enable-avcodec \
    --enable-avutil \
    --enable-swresample \
    --enable-swscale \
    --enable-avfilter \
    --enable-jni \
    --enable-mediacodec \
    --enable-protocol=file,pipe,fd,data,http,https,tcp,udp,rtp,hls,rtmp,rtmpt,rtmpe,rtmps,rtmpte,rtmpts \
    --enable-demuxer=mov,matroska,flv,mp3,aac,wav,ogg,m4v,h264,hevc,avi,mpegts,mpegps,mpegvideo,rtsp,rtp,hls,flac,wav,aiff,ac3,ape,asf,dash,webm_dash_manifest \
    --enable-muxer=flv,mpegts,mp4,mov,matroska,adts,mp3,wav,rtp,rtsp,hls \
    --enable-parser=h264,hevc,aac,aac_latm,ac3,mpegaudio,mpeg4video,mpegvideo,vp8,vp9,av1,vorbis,flac,opus \
    --enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,aac_adtstoasc,extract_extradata,vp9_superframe \
    --enable-decoder=h264,hevc,vp8,vp9,av1,mpeg4,mpeg2video,mjpeg,aac,aac_latm,mp3,vorbis,opus,flac,pcm_s16le,pcm_s16be,pcm_u8,pcm_alaw,pcm_mulaw,ac3,eac3 \
    --enable-decoder=h264_mediacodec,hevc_mediacodec,vp8_mediacodec,vp9_mediacodec,mpeg4_mediacodec \
    --enable-hwaccel=h264_mediacodec,hevc_mediacodec,vp8_mediacodec,vp9_mediacodec,mpeg4_mediacodec \
    --pkg-config-flags="--static" \
    || { echo "configure failed; see $BUILD_DIR/ffbuild/config.log"; cat "$BUILD_DIR/ffbuild/config.log" | tail -120; exit 1; }

JOBS=$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)
make -j"$JOBS"
make install

# --- stage into avf/thirdparty/ffmpeg/android/<abi>/ ------------------------
rm -rf "$OUT_DIR"
mkdir -p "$OUT_DIR/lib"
cp -f "$PREFIX/lib/"*.a "$OUT_DIR/lib/"

# Headers are shared across ABIs — install once into thirdparty/ffmpeg/include
INCLUDE_OUT="$SCRIPT_DIR/include"
rm -rf "$INCLUDE_OUT"
mkdir -p "$INCLUDE_OUT"
cp -rf "$PREFIX/include/." "$INCLUDE_OUT/"

# Drop a marker so we can tell at a glance which ffmpeg this is.
cat > "$OUT_DIR/VERSION.txt" <<EOF
FFmpeg $(cat "$FFMPEG_SRC/VERSION" 2>/dev/null || echo unknown)
NDK    $(basename "$ANDROID_NDK")
API    $API_LEVEL
ABI    $ABI
Built  $(date -u +%Y-%m-%dT%H:%M:%SZ)
Host   $(uname -srm)
EOF

echo
echo "Installed:"
ls -lh "$OUT_DIR/lib"
echo
echo "Headers at: $INCLUDE_OUT/libavformat/avformat.h ..."
echo "Done."
