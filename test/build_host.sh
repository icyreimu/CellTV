#!/bin/sh
# usage: test/build_host.sh OUTPUT FFMPEG_PREFIX MBEDTLS_DIR [CC] [extra flags]; run from build/host
OUT=$1 FF=$2 TLS=$3 CC=${4:-gcc}; shift 4
$CC -g -O2 -Wall -Wno-unused-function -Wno-format-truncation -D_GNU_SOURCE -DMBEDTLS_CONFIG_FILE='"mbedtls_celltv.h"' "$@" -I. -I../../src -I$TLS/include -I$FF/include \
 ../../src/app.c ../../src/ui.c ../../src/net.c ../../src/json.c ../../src/lists.c ../../src/player.c ../../src/dash.c ../../src/update.c ../../src/icons.c ../../src/picture.c ../../test/plat_host.c ../*_pem.c ../*_ttf.c $TLS/library/*.c -L$FF/lib -lavformat -lavcodec -lavutil -lm -lpthread -o $OUT
