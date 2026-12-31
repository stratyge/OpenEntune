#!/bin/sh
# Cross-build Monocypher 4.0.2 and lwIP 2.2.1 for cp-app (QNX ARMv7).
#
#   source scripts/env.sh
#   scripts/fetch-cp-deps.sh
#   scripts/build-cp-deps.sh
#
# Outputs:
#   $OPENENTUNE_BUILD/cp-deps/libmonocypher.a
#   $OPENENTUNE_BUILD/cp-deps/liblwip.a
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
if [ -z "${OPENENTUNE_ROOT:-}" ]; then
    . "$ROOT/scripts/env.sh"
fi

: "${OPENENTUNE_TP:?source scripts/env.sh first}"
: "${OPENENTUNE_BUILD:?source scripts/env.sh first}"

OUT=${OUT:-$OPENENTUNE_BUILD/cp-deps}
CC=${CC:-ntoarmv7-gcc}
AR=${AR:-ntoarmv7-ar}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 2)}
# DA01 (DM814X) target: single Cortex-A8, no VFPv4/FMA. See docs/da01-notes.md.
ARCHFLAGS="-mcpu=cortex-a8 -mtune=cortex-a8 -mfpu=neon -mfloat-abi=softfp -mno-unaligned-access"
CFLAGS="-O2 -fPIC -include stddef.h -DSA_RESTART=0 -ffunction-sections -fdata-sections $ARCHFLAGS"

MONO=$OPENENTUNE_TP/monocypher-4.0.2
LWIP=$OPENENTUNE_TP/lwip-2.2.1

if [ ! -f "$MONO/src/monocypher.c" ] || [ ! -f "$LWIP/src/core/init.c" ]; then
    echo "ERROR: cp-app dependencies missing (run scripts/fetch-cp-deps.sh)" >&2
    exit 1
fi

mkdir -p "$OUT/mono" "$OUT/lwip"

echo "==> compiling Monocypher 4.0.2"
for f in src/monocypher.c src/optional/monocypher-ed25519.c; do
    obj="$OUT/mono/$(basename "$f" .c).o"
    $CC $CFLAGS -w -Wno-pointer-sign -I"$MONO/src" -I"$MONO/src/optional" -c -o "$obj" "$MONO/$f"
done
rm -f "$OUT/libmonocypher.a"
$AR rcs "$OUT/libmonocypher.a" "$OUT/mono/monocypher.o" "$OUT/mono/monocypher-ed25519.o"

LWIP_SRCS="
core/init.c core/def.c core/inet_chksum.c core/ip.c core/mem.c core/memp.c
core/netif.c core/pbuf.c core/sys.c core/tcp.c core/tcp_in.c core/tcp_out.c
core/timeouts.c core/udp.c core/ipv6/ethip6.c core/ipv6/icmp6.c
core/ipv6/inet6.c core/ipv6/ip6.c core/ipv6/ip6_addr.c core/ipv6/ip6_frag.c
core/ipv6/mld6.c core/ipv6/nd6.c api/api_lib.c api/api_msg.c api/err.c
api/netbuf.c api/sockets.c api/tcpip.c netif/ethernet.c
core/ipv4/etharp.c core/ipv4/icmp.c core/ipv4/ip4.c core/ipv4/ip4_addr.c
core/ipv4/ip4_frag.c
"

echo "==> compiling lwIP 2.2.1"
LWIP_INC="-I$ROOT/apps/carplay/src/net/lwip_port -I$LWIP/src/include"
: > "$OUT/lwip/list"
for f in $LWIP_SRCS; do
    obj="$OUT/lwip/$(printf '%s' "$f" | tr '/' '_' | sed 's/\.c$/.o/')"
    echo "$obj" >> "$OUT/lwip/list"
done
# Run the compiles in parallel, then archive deterministically.
pids=""
for f in $LWIP_SRCS; do
    obj="$OUT/lwip/$(printf '%s' "$f" | tr '/' '_' | sed 's/\.c$/.o/')"
    $CC $CFLAGS -std=gnu99 -w -Wno-pointer-sign $LWIP_INC -c -o "$obj" "$LWIP/src/$f" &
    pids="$pids $!"
    # limit parallel jobs
    set -- $pids
    if [ "$#" -ge "$JOBS" ]; then
        wait "$1" || exit 1
        shift
        pids="$*"
    fi
done
for pid in $pids; do wait "$pid" || exit 1; done

rm -f "$OUT/liblwip.a"
# shellcheck disable=SC2046
$AR rcs "$OUT/liblwip.a" $(cat "$OUT/lwip/list")
echo "==> cp-app deps in $OUT"
ls -l "$OUT/libmonocypher.a" "$OUT/liblwip.a"
