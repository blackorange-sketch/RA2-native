#!/bin/sh
# Builds a minimal static FFmpeg (LGPL) with only the Bink demuxer and decoders, for runtime/bink.cpp.
#   tools/build_ffmpeg.sh <ffmpeg-src> <prefix> [android-ndk]    (with an NDK: arm64 Android, API 29)
set -e
SRC=$(cd "$1" && pwd); PREFIX=$2; NDK=$3
mkdir -p "$PREFIX/build" && cd "$PREFIX/build"
EXTRA=""
if [ -n "$NDK" ]; then
  TC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
  EXTRA="--enable-cross-compile --target-os=android --arch=aarch64 --cc=$TC/aarch64-linux-android29-clang --cxx=$TC/aarch64-linux-android29-clang++ --ar=$TC/llvm-ar --nm=$TC/llvm-nm --ranlib=$TC/llvm-ranlib --strip=$TC/llvm-strip"
fi
"$SRC/configure" --prefix="$PREFIX" $EXTRA --disable-everything --disable-programs --disable-doc --disable-avdevice \
  --disable-swresample --disable-swscale --disable-avfilter --disable-network --disable-iconv --disable-zlib --disable-bzlib \
  --disable-lzma --disable-xlib --disable-vaapi --disable-vdpau --disable-debug --enable-pic --enable-static --disable-shared \
  --enable-decoder=bink,binkaudio_rdft,binkaudio_dct --enable-demuxer=bink
make -j"$(nproc)" >/dev/null
make install >/dev/null
echo "FFmpeg (Bink only) installed to $PREFIX"
