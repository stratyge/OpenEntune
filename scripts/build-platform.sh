#!/bin/sh
# Cross-build the OpenEntune platform daemon (openentuned) for Entune 2.0.
#
# openentuned owns ACUA touch/keys, focus/selector, the shared QNX Screen
# H.264 decode/post pipeline, ALSA playback, Sound.exe VoiceIn/ECNR mic
# capture, and USB phone arbitration.  Projection apps connect to it over
# /tmp/openentune-platform.sock.
#
# Output:
#   $OPENENTUNE_BUILD/platform/openentuned
#   $OPENENTUNE_BUILD/platform/openentuned.stripped
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
if [ -z "${OPENENTUNE_ROOT:-}" ]; then
    . "$ROOT/scripts/env.sh"
fi

: "${OPENENTUNE_TP:?source scripts/env.sh first}"
: "${OPENENTUNE_BUILD:?source scripts/env.sh first}"
: "${OPENENTUNE_PREFIX:?source scripts/env.sh first}"
: "${QNX_TARGET:?source scripts/env.sh first}"

OUT=${OUT:-$OPENENTUNE_BUILD/platform}
PREFIX=$OPENENTUNE_PREFIX

CXX=${CXX:-ntoarmv7-g++}
CC=${CC:-ntoarmv7-gcc}
STRIP=${STRIP:-ntoarmv7-strip}
REPO=$ROOT

if [ ! -f "$PREFIX/lib/libscreen.so" ]; then
    echo "ERROR: $PREFIX/lib/libscreen.so not found (run scripts/gen-screen-stub.sh)" >&2
    exit 1
fi

make -C "$REPO/libs/libusb-shim" >/dev/null

# DA01 (DM814X) target: single Cortex-A8, no VFPv4/FMA. See docs/da01-notes.md.
ARCHFLAGS="-mcpu=cortex-a8 -mtune=cortex-a8 -mfpu=neon -mfloat-abi=softfp"
CXXFLAGS="-std=c++17 -O2 -fPIC -include stddef.h -DSA_RESTART=0 -Wno-narrowing -ffunction-sections -fdata-sections $ARCHFLAGS"
if [ -n "${OPENENTUNE_TEST_HOOKS:-}" ] && [ "$OPENENTUNE_TEST_HOOKS" != "0" ]; then
    CXXFLAGS="$CXXFLAGS -DOPENENTUNE_TEST_HOME_HOOK=1"
fi
CFLAGS="-O2 -fPIC -include stddef.h -ffunction-sections -fdata-sections $ARCHFLAGS"
CXXFLAGS="$CXXFLAGS -I$REPO/framework/include"
CXXFLAGS="$CXXFLAGS -I$PREFIX/include -I$OPENENTUNE_TP"
CXXFLAGS="$CXXFLAGS -I$REPO/libs/libusb-shim/include"
CXXFLAGS="$CXXFLAGS -I$REPO/targets/entune-2.0"
CXXFLAGS="$CXXFLAGS -I$REPO/targets/entune-2.0/include"
CXXFLAGS="$CXXFLAGS -I$REPO/targets/entune-2.0/acua"
CXXFLAGS="$CXXFLAGS -I$PREFIX/include/libavc"
CXXFLAGS="$CXXFLAGS -I$REPO/targets/entune-2.0/platform"

LDFLAGS="-Wl,--gc-sections -static-libstdc++ -static-libgcc"
LIBS="$REPO/libs/libusb-shim/libusb.a"
LIBS="$LIBS $PREFIX/lib/libavcdec.a $PREFIX/lib/libscreen.so"
LIBS="$LIBS -L$QNX_TARGET/armle-v7/lib -l:libasound.so.2"
LIBS="$LIBS -lusbdi -lsocket -lnbutil -lm -lstdc++fs"

mkdir -p "$OUT"

SRCS="main.cpp acua_input.cpp mic_capture.cpp platform_log.cpp selector.cpp video_service.cpp screen_video.cpp"
OBJS=""
for f in $SRCS; do
    obj="$OUT/${f%.cpp}.o"
    echo "==> compiling $f"
    $CXX $CXXFLAGS -c -o "$obj" "$REPO/targets/entune-2.0/platform/$f"
    OBJS="$OBJS $obj"
done
$CC $CFLAGS -I"$REPO/targets/entune-2.0/acua" -c -o "$OUT/acua_gotfix.o" "$REPO/targets/entune-2.0/acua/acua_gotfix.c"
$CC $CFLAGS -I"$REPO/targets/entune-2.0/acua" -c -o "$OUT/acua_gotfix_table.o" "$REPO/targets/entune-2.0/acua/acua_gotfix_table.c"
CCOMMON="-I$REPO/targets/entune-2.0 -I$REPO/targets/entune-2.0/platform"
for f in system_info oe_font oe_draw system_status boot_slot_info maintenance_log slot_backup; do
    $CC $CFLAGS $CCOMMON -c -o "$OUT/$f.o" "$REPO/targets/entune-2.0/$f.c"
done

echo "==> linking openentuned"
$CXX -o "$OUT/openentuned" $OBJS "$OUT/acua_gotfix.o" "$OUT/acua_gotfix_table.o" "$OUT/system_info.o" "$OUT/oe_font.o" "$OUT/oe_draw.o" "$OUT/system_status.o" "$OUT/boot_slot_info.o" "$OUT/maintenance_log.o" "$OUT/slot_backup.o" $LDFLAGS $LIBS
$STRIP -o "$OUT/openentuned.stripped" "$OUT/openentuned" 2>/dev/null || cp "$OUT/openentuned" "$OUT/openentuned.stripped"
echo "==> linking tone_test"
$CXX $CXXFLAGS -o "$OUT/tone_test" "$REPO/targets/entune-2.0/platform/tone_test.cpp" "$OUT/platform_log.o" $LDFLAGS -L$QNX_TARGET/armle-v7/lib -l:libasound.so.2 -lm
$STRIP -o "$OUT/tone_test.stripped" "$OUT/tone_test"
echo "==> linking mic_test"
$CXX $CXXFLAGS -o "$OUT/mic_test" "$REPO/targets/entune-2.0/platform/mic_test.cpp" "$OUT/mic_capture.o" "$OUT/platform_log.o" "$OUT/acua_gotfix.o" "$OUT/acua_gotfix_table.o" $LDFLAGS -L$QNX_TARGET/armle-v7/lib -l:libasound.so.2 -lm
$STRIP -o "$OUT/mic_test.stripped" "$OUT/mic_test"
echo "==> $OUT/openentuned"
ls -l "$OUT/openentuned" "$OUT/openentuned.stripped"
