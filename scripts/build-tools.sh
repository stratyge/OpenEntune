#!/bin/sh
# Cross-build the curated target-side diagnostics and transfer tools.
#
# Output: $OPENENTUNE_BUILD/tools/{b64recv,b64send,stock_log,touch_diag,screen_watch,entune-menu,entune-bootslot}
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
if [ -z "${OPENENTUNE_ROOT:-}" ]; then
    . "$ROOT/scripts/env.sh"
fi

: "${OPENENTUNE_BUILD:?source scripts/env.sh first}"
: "${OPENENTUNE_PREFIX:?source scripts/env.sh first}"

CC=${CC:-ntoarmv7-gcc}
AR=${AR:-ntoarmv7-ar}
OUT=${TOOLS_OUT:-$OPENENTUNE_BUILD/tools}
PREFIX=$OPENENTUNE_PREFIX
# DA01 (DM814X) target: single Cortex-A8, no VFPv4/FMA. entune-menu itself
# has no NEON intrinsics, so this is a safety formality here, not yet a
# fix for anything performance-sensitive (aa-app/cp-app are untouched).
ARCHFLAGS="-mcpu=cortex-a8 -mtune=cortex-a8 -mfpu=neon -mfloat-abi=softfp"

# Make sure the libscreen link stub exists.
if [ ! -f "$PREFIX/lib/libscreen.so" ]; then
    echo "ERROR: $PREFIX/lib/libscreen.so not found (run scripts/gen-screen-stub.sh)" >&2
    exit 1
fi

# b64recv needs the ACUA GOT fixer compiled alongside touch_diag, but
# b64recv itself is self-contained.
mkdir -p "$OUT/obj"

echo "==> building b64recv"
$CC -O2 -Wall -Wextra -s $ARCHFLAGS -I"$ROOT/framework/include" \
    "$ROOT/tools/b64recv.c" -o "$OUT/b64recv"

echo "==> building b64send"
$CC -O2 -Wall -Wextra -s $ARCHFLAGS -I"$ROOT/framework/include" \
    "$ROOT/tools/b64send.c" -o "$OUT/b64send" -lz

echo "==> building stock_log"
$CC -O2 -Wall -Wextra -s $ARCHFLAGS "$ROOT/tools/stock_log.c" -o "$OUT/stock_log"

echo "==> building touch_diag"
$CC -O2 $ARCHFLAGS -include stddef.h \
    -I"$ROOT/framework/include" \
    -I"$ROOT/targets/entune-2.0" \
    -I"$ROOT/targets/entune-2.0/include" \
    -I"$ROOT/targets/entune-2.0/acua" \
    "$ROOT/tools/touch_diag.c" \
    "$ROOT/targets/entune-2.0/oe_font.c" \
    "$ROOT/targets/entune-2.0/acua/acua_gotfix.c" \
    "$ROOT/targets/entune-2.0/acua/acua_gotfix_table.c" \
    -o "$OUT/touch_diag" \
    -L"$PREFIX/lib" -lscreen -lsocket

echo "==> building screen_watch"
$CC -O2 -Wall -Wextra $ARCHFLAGS -include stddef.h \
    -I"$ROOT/targets/entune-2.0/include" \
    "$ROOT/tools/screen_watch.c" \
    -o "$OUT/screen_watch" \
    -L"$PREFIX/lib" -lscreen -lsocket

echo "==> building entune-menu"
$CC -O2 -Wall -Wextra $ARCHFLAGS -include stddef.h \
    -I"$ROOT/targets/entune-2.0" \
    -I"$ROOT/framework/include" \
    -I"$ROOT/targets/entune-2.0/include" \
    -I"$ROOT/targets/entune-2.0/acua" \
    "$ROOT/tools/entune-menu.c" \
    "$ROOT/targets/entune-2.0/system_info.c" \
    "$ROOT/targets/entune-2.0/oe_font.c" \
    "$ROOT/targets/entune-2.0/oe_draw.c" \
    "$ROOT/targets/entune-2.0/system_status.c" \
    "$ROOT/targets/entune-2.0/boot_slot_info.c" \
    "$ROOT/targets/entune-2.0/maintenance_log.c" \
    "$ROOT/targets/entune-2.0/slot_backup.c" \
    "$ROOT/targets/entune-2.0/oe_sha256.c" \
    "$ROOT/targets/entune-2.0/ifs_image.c" \
    "$ROOT/targets/entune-2.0/install_payload.c" \
    "$ROOT/targets/entune-2.0/acua/acua_gotfix.c" \
    "$ROOT/targets/entune-2.0/acua/acua_gotfix_table.c" \
    -o "$OUT/entune-menu" \
    -L"$PREFIX/lib" -lscreen -lsocket -lnbutil

echo "==> building entune-bootslot"
$CC -O2 -Wall -Wextra $ARCHFLAGS -include stddef.h \
    -I"$ROOT/framework/include" \
    -I"$ROOT/targets/entune-2.0" \
    -I"$ROOT/targets/entune-2.0/acua" \
    "$ROOT/tools/entune-bootslot.c" \
    "$ROOT/targets/entune-2.0/slot_maintenance.c" \
    "$ROOT/targets/entune-2.0/slot_backup.c" \
    "$ROOT/targets/entune-2.0/maintenance_log.c" \
    "$ROOT/targets/entune-2.0/system_info.c" \
    "$ROOT/targets/entune-2.0/acua/acua_gotfix.c" \
    "$ROOT/targets/entune-2.0/acua/acua_gotfix_table.c" \
    -o "$OUT/entune-bootslot"
$STRIP -o "$OUT/entune-bootslot.stripped" "$OUT/entune-bootslot" \
    2>/dev/null || cp "$OUT/entune-bootslot" "$OUT/entune-bootslot.stripped"

$STRIP -o "$OUT/entune-menu.stripped" "$OUT/entune-menu" \
    2>/dev/null || cp "$OUT/entune-menu" "$OUT/entune-menu.stripped"

ls -l "$OUT/b64recv" "$OUT/b64send" "$OUT/touch_diag" "$OUT/screen_watch" \
    "$OUT/entune-menu" "$OUT/entune-menu.stripped" \
    "$OUT/entune-bootslot" "$OUT/entune-bootslot.stripped"
