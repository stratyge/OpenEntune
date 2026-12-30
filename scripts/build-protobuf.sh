#!/bin/sh
# Build protobuf 3.19.6 twice:
#   1. host protoc + libraries in $OPENENTUNE_BUILD/protobuf-host
#   2. target ARMv7 static libraries/headers in $OPENENTUNE_PREFIX
#
# The host protoc is used by scripts/build-aasdk.sh to generate the
# Android Auto aap_protobuf sources.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
if [ -z "${OPENENTUNE_ROOT:-}" ]; then
    . "$ROOT/scripts/env.sh"
fi

: "${OPENENTUNE_TP:?source scripts/env.sh first}"
: "${OPENENTUNE_BUILD:?source scripts/env.sh first}"
: "${OPENENTUNE_PREFIX:?source scripts/env.sh first}"

SRC=${PROTOBUF_SRC:-$OPENENTUNE_TP/protobuf-3.19.6/cmake}
HOST_BUILD=${PROTOBUF_HOST_BUILD:-$OPENENTUNE_BUILD/protobuf-host}
TARGET_BUILD=${PROTOBUF_TARGET_BUILD:-$OPENENTUNE_BUILD/protobuf-arm}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 2)}
# DA01 (DM814X) target: single Cortex-A8, no VFPv4/FMA. See docs/da01-notes.md.
ARCHFLAGS="-mcpu=cortex-a8 -mtune=cortex-a8 -mfpu=neon -mfloat-abi=softfp"

if [ ! -f "$SRC/CMakeLists.txt" ]; then
    echo "ERROR: protobuf source not found at $SRC (run scripts/fetch-deps.sh)" >&2
    exit 1
fi

echo "==> configuring host protobuf ($HOST_BUILD)"
# scripts/env.sh exports CC/CXX as the ARM cross-compiler, and prepends
# $QNX_HOST/usr/bin (which may hold plain-named as/ld/etc. symlinks pointed
# at the ARM cross-binutils) to PATH for the whole shell session. Without
# both an explicit compiler override and a clean PATH here, this *host*
# protoc build picks up the cross toolchain -- either producing an ARM
# protoc the host can't execute ("Exec format error"), or failing with
# "as: unrecognized option '--64'" when host cc hands off to the wrong as.
HOST_PATH=$(printf '%s\n' "$PATH" | tr ':' '\n' | grep -vF "$QNX_HOST/usr/bin" | paste -sd: -)
env PATH="$HOST_PATH" cmake -S "$SRC" -B "$HOST_BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=/usr/bin/cc \
    -DCMAKE_CXX_COMPILER=/usr/bin/c++ \
    -DCMAKE_INSTALL_PREFIX="$OPENENTUNE_BUILD/host" \
    -Dprotobuf_BUILD_TESTS=OFF \
    -Dprotobuf_BUILD_CONFORMANCE=OFF \
    -Dprotobuf_BUILD_EXAMPLES=OFF \
    -Dprotobuf_BUILD_LIBPROTOC=OFF \
    -Dprotobuf_BUILD_PROTOC_BINARIES=ON \
    -Dprotobuf_BUILD_SHARED_LIBS=OFF

echo "==> building host protobuf"
env PATH="$HOST_PATH" cmake --build "$HOST_BUILD" -j "$JOBS"
env PATH="$HOST_PATH" cmake --install "$HOST_BUILD"

echo "==> configuring target protobuf ($TARGET_BUILD)"
cmake -S "$SRC" -B "$TARGET_BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$ROOT/scripts/qnx-armv7.cmake" \
    -DCMAKE_INSTALL_PREFIX="$OPENENTUNE_PREFIX" \
    -DCMAKE_CXX_FLAGS="-include stddef.h -O2 $ARCHFLAGS -ffunction-sections -fdata-sections" \
    -DCMAKE_C_FLAGS="-include stddef.h -O2 $ARCHFLAGS -ffunction-sections -fdata-sections" \
    -Dprotobuf_BUILD_TESTS=OFF \
    -Dprotobuf_BUILD_CONFORMANCE=OFF \
    -Dprotobuf_BUILD_EXAMPLES=OFF \
    -Dprotobuf_BUILD_LIBPROTOC=OFF \
    -Dprotobuf_BUILD_PROTOC_BINARIES=OFF \
    -Dprotobuf_BUILD_SHARED_LIBS=OFF

echo "==> building target protobuf"
cmake --build "$TARGET_BUILD" -j "$JOBS"
cmake --install "$TARGET_BUILD"

echo "==> protobuf ready (protoc: $HOST_BUILD/protoc)"
