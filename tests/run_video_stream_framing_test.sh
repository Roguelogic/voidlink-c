#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
BUILD_DIR=$(mktemp -d "${TMPDIR:-/tmp}/moonlight-video-stream-framing.XXXXXX")
trap 'rm -rf "$BUILD_DIR"' EXIT
OPUS_INCLUDE=${OPUS_INCLUDE:-"$ROOT/../../libs/opus/include/opus"}
CC=${CC:-cc}

"$CC" -std=c11 -Wall -Wextra -Werror -I"$ROOT/src" -I"$OPUS_INCLUDE" \
    "$ROOT/tests/video_stream_framing_test.c" -o "$BUILD_DIR/video_stream_framing_test"

"$BUILD_DIR/video_stream_framing_test"
