#!/bin/sh
# Cross-build cp-app, the GPLv3 CarPlay projection client for Entune 2.0.
#
#   source scripts/env.sh
#   scripts/fetch-cp-deps.sh
#   scripts/build-cp-deps.sh
#   scripts/build-cp-app.sh
#
# Output:
#   $OPENENTUNE_BUILD/cp-app/cp-app
#   $OPENENTUNE_BUILD/cp-app/cp-app.stripped
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
if [ -z "${OPENENTUNE_ROOT:-}" ]; then
    . "$ROOT/scripts/env.sh"
fi

: "${OPENENTUNE_BUILD:?source scripts/env.sh first}"
: "${OPENENTUNE_PREFIX:?source scripts/env.sh first}"
: "${OPENENTUNE_TP:?source scripts/env.sh first}"

OUT=${OUT:-$OPENENTUNE_BUILD/cp-app}
CXX=${CXX:-ntoarmv7-g++}
CC=${CC:-ntoarmv7-gcc}
STRIP=${STRIP:-ntoarmv7-strip}
REPO=$ROOT
DEPS=$OPENENTUNE_BUILD/cp-deps

# DA01 (DM814X) target: single Cortex-A8, no VFPv4/FMA. See docs/da01-notes.md.
ARCHFLAGS="-mcpu=cortex-a8 -mtune=cortex-a8 -mfpu=neon -mfloat-abi=softfp -mno-unaligned-access"
CXXFLAGS="-std=c++17 -O2 -fPIC -include stddef.h -DSA_RESTART=0 -Wno-narrowing -ffunction-sections -fdata-sections $ARCHFLAGS"
CFLAGS="-std=gnu99 -O2 -fPIC -include stddef.h -DSA_RESTART=0 -ffunction-sections -fdata-sections $ARCHFLAGS"
INC="-I$REPO/apps/carplay/src -I$REPO/framework/include -I$OPENENTUNE_PREFIX/include"
INC="$INC -I$REPO/apps/carplay/src/net/lwip_port -I$OPENENTUNE_TP/lwip-2.2.1/src/include"
INC="$INC -I$OPENENTUNE_TP/monocypher-4.0.2/src -I$OPENENTUNE_TP/monocypher-4.0.2/src/optional"

LDFLAGS="-Wl,--gc-sections -static-libstdc++ -static-libgcc"
MBEDLIBS="$OPENENTUNE_PREFIX/lib/libmbedtls.a $OPENENTUNE_PREFIX/lib/libmbedx509.a $OPENENTUNE_PREFIX/lib/libmbedcrypto.a"
LIBS="$MBEDLIBS $DEPS/liblwip.a $DEPS/libmonocypher.a -lusbdi -lsocket -lm"

if [ ! -f "$DEPS/liblwip.a" ] || [ ! -f "$DEPS/libmonocypher.a" ]; then
    echo "ERROR: cp-app third-party libraries missing; run scripts/build-cp-deps.sh" >&2
    exit 1
fi

mkdir -p "$OUT/obj"

CPP_SRCS="
main.cpp
platform/PlatformBridge.cpp
session/Session.cpp
session/WiredBench.cpp
transport/UsbLink.cpp
usb/UsbProbe.cpp
mfi/MfiProbe.cpp
util/Log.cpp
media/video/H264.cpp
media/video/VideoReceiver.cpp
media/audio/AudioReceiver.cpp
media/mic/MicSender.cpp
input/TouchInput.cpp
framework
"
C_SRCS="
core/Compat.c
core/Crash.c
bplist/Bplist.c
crypto/Crypto.c
lockdown/Lockdown.c
iap2/Iap2.c
airplay/AirPlay.c
mfi/MfiChip.c
media/audio/AudioFormat.c
net/Ncm.c
net/NetLwip.c
net/lwip_port/sys_arch.c
usb/CpUsb.c
"

OBJS=""
for f in $CPP_SRCS; do
    [ "$f" = "framework" ] && continue
    obj="$OUT/obj/$(printf '%s' "$f" | tr '/' '_').o"
    echo "==> compiling $f"
    $CXX $CXXFLAGS $INC -c -o "$obj" "$REPO/apps/carplay/src/$f"
    OBJS="$OBJS $obj"
done

for f in $C_SRCS; do
    obj="$OUT/obj/$(printf '%s' "$f" | tr '/' '_').o"
    echo "==> compiling $f"
    $CC $CFLAGS -w $INC -c -o "$obj" "$REPO/apps/carplay/src/$f"
    OBJS="$OBJS $obj"
done

echo "==> compiling shared PlatformClient.cpp"
$CXX $CXXFLAGS $INC -c -o "$OUT/obj/PlatformClient.o" "$REPO/framework/src/PlatformClient.cpp"
OBJS="$OBJS $OUT/obj/PlatformClient.o"

echo "==> linking cp-app"
$CXX -o "$OUT/cp-app" $OBJS $LDFLAGS $LIBS

$STRIP -o "$OUT/cp-app.stripped" "$OUT/cp-app" 2>/dev/null || cp "$OUT/cp-app" "$OUT/cp-app.stripped"

echo "==> $OUT/cp-app"
ls -l "$OUT/cp-app" "$OUT/cp-app.stripped"
