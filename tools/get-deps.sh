#!/bin/sh
# Fetches FFmpeg and Mbed TLS and builds FFmpeg for the PS3. Results: deps/ffmpeg-ps3 and deps/mbedtls.
# Needs PS3DEV and PSL1GHT to be set and ppu-gcc in PATH.
set -e
cd "$(dirname "$0")/.."
ROOT=$PWD
: "${PS3DEV:?is not set}" "${PSL1GHT:?is not set}"
command -v ppu-gcc >/dev/null || { echo "ppu-gcc is not in PATH"; exit 1; }

fetch() {   # folder, repository, commit
    [ -f "$1/.fetched" ] && return
    git init -q "$1"
    git -C "$1" fetch -q --depth 1 "$2" "$3"
    git -C "$1" -c advice.detachedHead=false checkout -q -f FETCH_HEAD
}
mkdir -p deps/src
# n4.4.5 and v2.28.8
fetch deps/src/ffmpeg https://github.com/FFmpeg/FFmpeg 9bcede27c26b2f7cd469ab6b5c8b9694c30cfca3
fetch deps/mbedtls https://github.com/Mbed-TLS/mbedtls 5a764e5555c64337ed17444410269ff21cb617b1
touch deps/mbedtls/.fetched
if [ ! -f deps/src/ffmpeg/.fetched ]; then
    git -C deps/src/ffmpeg apply "$ROOT/deps/ffmpeg-4.4.5-celltv.patch"
    touch deps/src/ffmpeg/.fetched
fi

. deps/ffmpeg-options.sh
mkdir -p deps/src/ffmpeg-build
cd deps/src/ffmpeg-build
# not --enable-small: this compiler crashes on it
../ffmpeg/configure $FFCOMMON --enable-protocol=celltvhttp,celltvhttps \
  --enable-cross-compile --cross-prefix=ppu- --arch=ppc64 --cpu=cell --target-os=none \
  --disable-asm --disable-altivec --disable-runtime-cpudetect --prefix="$ROOT/deps/ffmpeg-ps3" \
  --extra-cflags="-mcpu=cell -mhard-float -ffunction-sections -fdata-sections -fno-strict-aliasing -D_GNU_SOURCE -I$PSL1GHT/ppu/include" \
  --extra-ldflags="-L$PSL1GHT/ppu/lib" --extra-libs="-lrt -llv2"
make -j"$(nproc)"
make install
