#!/bin/sh
# Build and run the host tests for cp-app's protocol core and dependencies.
#
#   source scripts/env.sh
#   scripts/fetch-cp-deps.sh
#   scripts/test-cp-app.sh
#
# Uses the host gcc/g++ and emits Linux test binaries below
# $OPENENTUNE_BUILD/host-tests.  Nothing is installed on the target.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
if [ -z "${OPENENTUNE_ROOT:-}" ]; then
    . "$ROOT/scripts/env.sh"
fi

: "${OPENENTUNE_BUILD:?source scripts/env.sh first}"
: "${OPENENTUNE_TP:?source scripts/env.sh first}"

OUT=${OUT:-$OPENENTUNE_BUILD/host-tests}
HOST_MBED=${HOST_MBED:-$OPENENTUNE_BUILD/host-mbedtls}
MONO=$OPENENTUNE_TP/monocypher-4.0.2
LWIP=$OPENENTUNE_TP/lwip-2.2.1
SRC=$ROOT/apps/carplay/src
TESTS=$ROOT/apps/carplay/tests

if [ -f "$OPENENTUNE_TP/mbedtls-2.28.8/CMakeLists.txt" ]; then
    MBED=$OPENENTUNE_TP/mbedtls-2.28.8
elif [ -f "$ROOT/../third_party/mbedtls-2.28.8/CMakeLists.txt" ]; then
    MBED=$ROOT/../third_party/mbedtls-2.28.8
else
    echo "ERROR: mbedTLS 2.28.8 source not found" >&2
    exit 1
fi

if [ ! -f "$MONO/src/monocypher.c" ] || [ ! -f "$LWIP/src/core/init.c" ]; then
    echo "ERROR: run scripts/fetch-cp-deps.sh first" >&2
    exit 1
fi

JOBS=${JOBS:-$(nproc 2>/dev/null || echo 2)}
mkdir -p "$OUT" "$OUT/lwip"

echo "==> host mbedcrypto"
if [ ! -f "$HOST_MBED/library/libmbedcrypto.a" ]; then
    env -u CC -u CXX -u AR -u RANLIB -u STRIP -u CFLAGS -u LDFLAGS \
        cmake -S "$MBED" -B "$HOST_MBED" -G Ninja \
        -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++ \
        -DCMAKE_BUILD_TYPE=Release -DENABLE_PROGRAMS=OFF -DENABLE_TESTING=OFF \
        -DENABLE_ZLIB_SUPPORT=OFF -DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
        -DMBEDTLS_FATAL_WARNINGS=OFF >/dev/null
    env -u CC -u CXX -u AR -u RANLIB -u STRIP \
        cmake --build "$HOST_MBED" --target mbedcrypto -j "$JOBS" >/dev/null
fi
MBED_INC="-I$MBED/include"
MBED_LIB="$HOST_MBED/library/libmbedcrypto.a"

echo "==> host Monocypher"
gcc -O2 -w -I"$MONO/src" -I"$MONO/src/optional" -c "$MONO/src/monocypher.c" -o "$OUT/monocypher.o"
gcc -O2 -w -I"$MONO/src" -I"$MONO/src/optional" -c "$MONO/src/optional/monocypher-ed25519.c" -o "$OUT/monocypher-ed25519.o"

INC="-I$SRC -I$ROOT/framework/include $MBED_INC -I$MONO/src -I$MONO/src/optional"
COMMON="$OUT/monocypher.o $OUT/monocypher-ed25519.o $MBED_LIB -lpthread -lm"

gcc -O2 -fPIC -include stddef.h -DSA_RESTART=0 $INC -c "$SRC/core/Compat.c" -o "$OUT/Compat.o"
gcc -O2 -fPIC -include stddef.h -DSA_RESTART=0 $INC -w -c "$SRC/crypto/Crypto.c" -o "$OUT/Crypto.o"
gcc -O2 -fPIC -include stddef.h -DSA_RESTART=0 $INC -w -c "$SRC/bplist/Bplist.c" -o "$OUT/Bplist.o"
gcc -O2 -fPIC -include stddef.h -DSA_RESTART=0 $INC -w -c "$SRC/net/NetPosix.c" -o "$OUT/NetPosix.o"
gcc -O2 -fPIC -include stddef.h -DSA_RESTART=0 $INC -w -c "$SRC/media/audio/AudioFormat.c" -o "$OUT/AudioFormat.o"
gcc -O2 -fPIC -include stddef.h -DSA_RESTART=0 $INC -w -c "$SRC/iap2/Iap2.c" -o "$OUT/Iap2.o"
gcc -O2 -fPIC -include stddef.h -DSA_RESTART=0 $INC -w -c "$SRC/airplay/AirPlay.c" -o "$OUT/AirPlay.o"

echo "==> building tests"
gcc -O2 $INC -o "$OUT/test_bplist" "$TESTS/test_bplist.c" "$OUT/Bplist.o"
gcc -O2 $INC -o "$OUT/test_crypto" "$TESTS/test_crypto.c" "$OUT/Compat.o" "$OUT/Crypto.o" $COMMON
gcc -O2 $INC -o "$OUT/test_protocol" "$TESTS/test_protocol.c" \
    "$OUT/Compat.o" "$OUT/Crypto.o" "$OUT/Bplist.o" "$OUT/NetPosix.o" \
    "$OUT/AudioFormat.o" "$OUT/Iap2.o" "$OUT/AirPlay.o" $COMMON
g++ -O2 -std=c++17 $INC -o "$OUT/test_media" "$TESTS/test_media.cpp" \
    "$SRC/media/video/H264.cpp" "$SRC/media/mic/MicSender.cpp" "$SRC/util/Log.cpp" \
    "$OUT/Compat.o" "$OUT/Crypto.o" "$OUT/NetPosix.o" "$OUT/AudioFormat.o" $COMMON

# The chip driver includes QNX headers; the test brings the few names it needs.
mkdir -p "$OUT/qnx-stub/sys"
: > "$OUT/qnx-stub/sys/iomsg.h"
: > "$OUT/qnx-stub/sys/neutrino.h"
gcc -O2 -w -I"$OUT/qnx-stub" $INC -o "$OUT/test_mfi_chip" "$TESTS/test_mfi_chip.c" -lpthread

echo "==> running non-network tests"
"$OUT/test_bplist"
"$OUT/test_crypto"
"$OUT/test_media"
"$OUT/test_protocol"
"$OUT/test_mfi_chip"

# Host lwIP for the NCM end-to-end test.
echo "==> building host lwIP for NCM test"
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
LWIP_INC="-I$SRC/net/lwip_port -I$LWIP/src/include -I$SRC"
LWIP_OBJS=""
for f in $LWIP_SRCS; do
    obj="$OUT/lwip/$(printf '%s' "$f" | tr '/' '_' | sed 's/\.c$/.o/')"
    if [ ! -f "$obj" ] || [ "$LWIP/src/$f" -nt "$obj" ]; then
        gcc -O2 -w -std=gnu99 -include stddef.h -DSA_RESTART=0 $LWIP_INC -c "$LWIP/src/$f" -o "$obj"
    fi
    LWIP_OBJS="$LWIP_OBJS $obj"
done
gcc -O2 -w -include stddef.h -DSA_RESTART=0 $LWIP_INC -c "$SRC/net/lwip_port/sys_arch.c" -o "$OUT/lwip/sys_arch.o"
gcc -O2 -w -include stddef.h -DSA_RESTART=0 $LWIP_INC -c "$SRC/net/Ncm.c" -o "$OUT/lwip/Ncm.o"
gcc -O2 -w -include stddef.h -DSA_RESTART=0 $LWIP_INC -c "$SRC/net/NetLwip.c" -o "$OUT/lwip/NetLwip.o"
gcc -O2 $LWIP_INC -o "$OUT/test_ncm_host" "$TESTS/test_ncm_host.c" \
    "$OUT/lwip/Ncm.o" "$OUT/lwip/NetLwip.o" "$OUT/lwip/sys_arch.o" \
    $LWIP_OBJS "$OUT/Compat.o" "$OUT/Crypto.o" $COMMON

echo "==> running NCM/lwIP test"
"$OUT/test_ncm_host"

echo "==> all cp-app host tests passed"
