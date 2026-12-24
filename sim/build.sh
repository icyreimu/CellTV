#!/bin/sh
# Builds the simulator.   usage: sim/build.sh [FFMPEG_PREFIX]
# Without FFMPEG_PREFIX, video decoding is missing. It must be an FFmpeg with the h264 and mpeg2video
# decoders, built for big-endian powerpc64 Linux; see docs/TESTING.md.
cd "$(dirname "$0")" || exit 1
F="" L=""
[ -n "$1" ] && F="-DVDEC -I$1/include" L="-L$1/lib -lavcodec -lavutil"
powerpc64-linux-gnu-gcc -mabi=elfv1 -O1 -g -fno-stack-protector -static -w -Wl,-Ttext-segment=0x70000000 -Iinc $F \
  sim.c tramp.S -o sim $L -lpthread -lm 2>&1 | grep -vi "statically linked\|in function" | head -20
[ -x sim ]
