#!/usr/bin/env bash
# Builds the part of FFmpeg that plays the game's movies (Bink 1) into build/ffmpeg.
# Optional: without it the game is built the same, and skips its movies.
#
#   ./build_ffmpeg.sh                         downloads the source from ffmpeg.org
#   ./build_ffmpeg.sh ffmpeg-8.1.2.tar.xz     uses a copy you already have
#
# Needs VitaSDK (VITASDK set), make, tar with xz, and curl for the download. On Windows run it in Git Bash or MSYS2.
set -euo pipefail

VERSION=8.1.2
SHA256=464beb5e7bf0c311e68b45ae2f04e9cc2af88851abb4082231742a74d97b524c

here=$(cd "$(dirname "$0")" && pwd)
: "${VITASDK:?set VITASDK to the folder of your VitaSDK}"
if command -v cygpath >/dev/null; then VITASDK=$(cygpath "$VITASDK"); fi
export PATH="$VITASDK/bin:$PATH"
command -v arm-vita-eabi-gcc >/dev/null || { echo "arm-vita-eabi-gcc was not found in $VITASDK/bin"; exit 1; }
command -v make >/dev/null || { echo "make was not found"; exit 1; }
sum() { if command -v sha256sum >/dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1 | tr -d '\\'; }

# FFmpeg cannot be built in a folder with a space in its name, so not here
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
if [ $# -gt 0 ]; then cp "$1" "$work/ffmpeg.tar.xz"
else curl -fL -o "$work/ffmpeg.tar.xz" "https://ffmpeg.org/releases/ffmpeg-$VERSION.tar.xz"; fi
[ "$(sum "$work/ffmpeg.tar.xz")" = "$SHA256" ] || { echo "this is not the expected ffmpeg-$VERSION.tar.xz"; exit 1; }
cd "$work"
tar -xJf ffmpeg.tar.xz
cd "ffmpeg-$VERSION"

# no compiler for the PC itself is needed: this part of FFmpeg has no helper programs to run, so any will do as host-cc
./configure --prefix="$work/out" \
    --enable-cross-compile --cross-prefix=arm-vita-eabi- --host-cc=arm-vita-eabi-gcc --target-os=none --arch=armv7-a --cpu=cortex-a9 \
    --disable-shared --enable-static --disable-runtime-cpudetect --disable-armv5te --disable-armv6t2 \
    --disable-autodetect --disable-pthreads --disable-network --disable-debug --disable-programs --disable-doc \
    --disable-everything --disable-avdevice --disable-avfilter \
    --enable-demuxer=bink --enable-decoder=bink,binkaudio_rdft --enable-swscale --enable-swresample \
    --extra-cflags="-std=gnu11 -D_BSD_SOURCE -Wno-error=implicit-function-declaration -Wno-error=int-conversion -Wno-error=incompatible-pointer-types"
make -j"$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
make install

mkdir -p "$here/build/ffmpeg"
cp -R "$work/out/include" "$work/out/lib" "$here/build/ffmpeg/"
echo "done: FFmpeg is in build/ffmpeg"