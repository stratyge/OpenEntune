#!/bin/sh
# Cross-build the Android Auto projection app (aa-app) for Entune 2.0.
# aa-app now uses the shared openentuned platform daemon via PlatformClient.
#
#   source scripts/env.sh
#   scripts/build-aasdk.sh          # once, or after aasdk changes
#   scripts/build-libavc.sh         # once, or after libavc changes
#   scripts/build-aa-app.sh
#
# Inputs (all outside the repo, see .gitignore):
#   $OPENENTUNE_TP/aasdk            aasdk source
#   $OPENENTUNE_TP/boost            Boost 1.83.0 headers
#   $OPENENTUNE_PREFIX              sysroot with protobuf, mbedtls, libavc,
#                                   and the libscreen.so link stub
#   $OPENENTUNE_BUILD/aasdk-arm/libaasdk.a
#
# Output:
#   $OPENENTUNE_BUILD/aa-app/aa-app
#   $OPENENTUNE_BUILD/aa-app/aa-app.stripped
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
if [ -z "${OPENENTUNE_ROOT:-}" ]; then
    . "$ROOT/scripts/env.sh"
fi

: "${OPENENTUNE_TP:?source scripts/env.sh first}"
: "${OPENENTUNE_BUILD:?source scripts/env.sh first}"
: "${OPENENTUNE_PREFIX:?source scripts/env.sh first}"
: "${QNX_TARGET:?source scripts/env.sh first}"

AASDK_SRC=${AASDK_SRC:-$OPENENTUNE_TP/aasdk}
AASDK_LIB=${AASDK_LIB:-$OPENENTUNE_BUILD/aasdk-arm}
OUT=${OUT:-$OPENENTUNE_BUILD/aa-app}
PREFIX=$OPENENTUNE_PREFIX

CXX=${CXX:-ntoarmv7-g++}
CC=${CC:-ntoarmv7-gcc}
STRIP=${STRIP:-ntoarmv7-strip}

REPO=$ROOT

if [ ! -f "$AASDK_LIB/libaasdk.a" ]; then
    echo "ERROR: $AASDK_LIB/libaasdk.a not found (run scripts/build-aasdk.sh)" >&2
    exit 1
fi
if [ ! -f "$PREFIX/lib/libscreen.so" ]; then
    echo "ERROR: $PREFIX/lib/libscreen.so not found (run scripts/gen-screen-stub.sh)" >&2
    exit 1
fi

# Keep the libusb shim archive current; it is a plain static library.
make -C "$REPO/libs/libusb-shim" >/dev/null

# The DRA74x is a dual Cortex-A15 with NEON + VFPv4.
# DA01 (DM814X) target: single Cortex-A8, no VFPv4/FMA. See docs/da01-notes.md.
ARCHFLAGS="-mcpu=cortex-a8 -mtune=cortex-a8 -mfpu=neon -mfloat-abi=softfp"

CXXFLAGS="-std=c++17 -O2 -fPIC -include stddef.h -DSA_RESTART=0 -Wno-narrowing -ffunction-sections -fdata-sections"
CXXFLAGS="$CXXFLAGS $ARCHFLAGS"
CFLAGS="-O2 -fPIC -include stddef.h -ffunction-sections -fdata-sections $ARCHFLAGS"
# libs/aasdk-port/include must precede the SDP so that <openssl/ssl.h>
# resolves to the mbedTLS-backed compatibility header.
CXXFLAGS="$CXXFLAGS -I$REPO/libs/aasdk-port/include"
CXXFLAGS="$CXXFLAGS -I$AASDK_SRC/include -I$AASDK_LIB/gen -I$PREFIX/include -I$OPENENTUNE_TP"
CXXFLAGS="$CXXFLAGS -I$REPO/libs/libusb-shim/include"
# screen/screen.h shim (the QNX 6.5 sysroot has no Screen headers).
CXXFLAGS="$CXXFLAGS -I$REPO/targets/entune-2.0/include"
# ACUA panel touch/key listener support.
CXXFLAGS="$CXXFLAGS -I$REPO/targets/entune-2.0/acua"
# AOSP libavc (the H.264 decoder Android itself uses).
CXXFLAGS="$CXXFLAGS -I$REPO/framework/include"
CXXFLAGS="$CXXFLAGS -I$PREFIX/include/libavc"

LDFLAGS="-Wl,--gc-sections"
# The target's libstdc++.so.6 is the GCC 4.4.2 build and has no __cxx11
# symbols, so the C++ runtime is linked in statically.  std::filesystem
# (used by aasdk's ModernLogger) still lives in its own archive.
LDFLAGS="$LDFLAGS -static-libstdc++ -static-libgcc"
LIBS="$AASDK_LIB/libaasdk.a $REPO/libs/libusb-shim/libusb.a"
LIBS="$LIBS $PREFIX/lib/libmbedtls.a $PREFIX/lib/libmbedx509.a $PREFIX/lib/libmbedcrypto.a"
LIBS="$LIBS $PREFIX/lib/libprotobuf.a"
# QNX io-audio ALSA API (libasound.so.2 lives in /proc/boot on the target).
LIBS="$LIBS -L$QNX_TARGET/armle-v7/lib -l:libasound.so.2"
LIBS="$LIBS -lusbdi -lsocket -lm -lstdc++fs"

mkdir -p "$OUT"

echo "==> compiling aa-app"
$CXX $CXXFLAGS -c -o "$OUT/main.o" "$REPO/apps/android-auto/src/main.cpp"
$CXX $CXXFLAGS -c -o "$OUT/PlatformClient.o" "$REPO/framework/src/PlatformClient.cpp"

echo "==> linking"
$CXX -o "$OUT/aa-app" "$OUT/main.o" "$OUT/PlatformClient.o" $LDFLAGS $LIBS

$STRIP -o "$OUT/aa-app.stripped" "$OUT/aa-app" 2>/dev/null || cp "$OUT/aa-app" "$OUT/aa-app.stripped"

echo "==> $OUT/aa-app"
ls -l "$OUT/aa-app" "$OUT/aa-app.stripped"
