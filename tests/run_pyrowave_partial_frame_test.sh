#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BUILD_DIR=${TMPDIR:-/tmp}/moonlight-common-pyrowave-partial-test
mkdir -p "$BUILD_DIR"
OPUS_INCLUDE=${OPUS_INCLUDE:-"$ROOT/../../libs/opus/include/opus"}
CC=${CC:-cc}

"$CC" -std=c11 -Wall -Wextra -Werror -Wno-unused-parameter -DLC_DEBUG -DHAS_SOCKLEN_T \
    -fsanitize=address,undefined \
    -I"$ROOT/src" -I"$ROOT/enet/include" -I"$OPUS_INCLUDE" \
    -I"$ROOT/nanors" -I"$ROOT/nanors/deps" -I"$ROOT/nanors/deps/obl" \
    "$ROOT/src/RtpVideoQueue.c" \
    "$ROOT/src/VideoDepacketizer.c" \
    "$ROOT/src/LinkedBlockingQueue.c" \
    "$ROOT/src/ByteBuffer.c" \
    "$ROOT/src/rswrapper.c" \
    "$ROOT/tests/pyrowave_partial_frame_test.c" \
    -o "$BUILD_DIR/pyrowave_partial_frame_test"

"$BUILD_DIR/pyrowave_partial_frame_test"
