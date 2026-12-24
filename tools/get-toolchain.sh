#!/bin/sh
# Downloads the ready-made PS3 toolchain (GCC 13.2.0 with PSL1GHT) for x86-64 Linux into ./ps3dev.
# Afterwards:  export PS3DEV=$PWD/ps3dev PSL1GHT=$PWD/ps3dev PATH=$PATH:$PWD/ps3dev/bin:$PWD/ps3dev/ppu/bin
set -e
cd "$(dirname "$0")/.."
TAG=nightly-2026-12-18
SUM=3bba4b949e1c01f6bda368faab309045af54799ee971e955f81dc5d0a3faa929
if [ -x ps3dev/ppu/bin/ppu-gcc ]; then echo "The toolchain is already in ps3dev/"; exit 0; fi
curl -fL --retry 3 -o ps3dev.tar.gz "https://github.com/ps3dev/ps3dev/releases/download/$TAG/ps3dev-linux-X64.tar.gz"
echo "$SUM  ps3dev.tar.gz" | sha256sum -c -
tar xzf ps3dev.tar.gz
rm ps3dev.tar.gz
ps3dev/ppu/bin/ppu-gcc --version | head -1
