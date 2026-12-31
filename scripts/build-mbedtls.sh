#!/bin/sh
# Cross-build mbedTLS 2.28.8 for QNX Neutrino 6.5.0 / ARMv7-A.
#
# Requires the mbedTLS source tree (with the X.509 timezone patch applied)
# from scripts/fetch-deps.sh.  Installs static libraries and headers into
# $OPENENTUNE_PREFIX.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
if [ -z "${OPENENTUNE_ROOT:-}" ]; then
    . "$ROOT/scripts/env.sh"
fi

: "${OPENENTUNE_TP:?source scripts/env.sh first}"
: "${OPENENTUNE_BUILD:?source scripts/env.sh first}"
: "${OPENENTUNE_PREFIX:?source scripts/env.sh first}"

SRC=${MBEDTLS_SRC:-$OPENENTUNE_TP/mbedtls-2.28.8}
BUILD=${MBEDTLS_BUILD:-$OPENENTUNE_BUILD/mbedtls}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 2)}
# DA01 (DM814X) target: single Cortex-A8, no VFPv4/FMA. See docs/da01-notes.md.
ARCHFLAGS="-mcpu=cortex-a8 -mtune=cortex-a8 -mfpu=neon -mfloat-abi=softfp -mno-unaligned-access"

if [ ! -f "$SRC/CMakeLists.txt" ]; then
    echo "ERROR: mbedTLS source not found at $SRC (run scripts/fetch-deps.sh)" >&2
    exit 1
fi

echo "==> configuring mbedTLS ($BUILD)"
cmake -S "$SRC" -B "$BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$ROOT/scripts/qnx-armv7.cmake" \
    -DCMAKE_INSTALL_PREFIX="$OPENENTUNE_PREFIX" \
    -DCMAKE_C_FLAGS="$OPENENTUNE_CFLAGS $ARCHFLAGS -ffunction-sections -fdata-sections" \
    -DENABLE_PROGRAMS=OFF \
    -DENABLE_TESTING=OFF \
    -DENABLE_ZLIB_SUPPORT=OFF \
    -DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
    -DMBEDTLS_FATAL_WARNINGS=OFF

echo "==> building mbedTLS"
cmake --build "$BUILD" -j "$JOBS"
cmake --install "$BUILD"

echo "==> mbedTLS installed in $OPENENTUNE_PREFIX"
