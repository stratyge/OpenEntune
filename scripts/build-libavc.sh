#!/bin/sh
# Cross-build AOSP libavc (the H.264 decoder Android uses) for QNX 6.5
# ARMv7-A with the NEON assembly enabled.
#
# Produces $OPENENTUNE_PREFIX/lib/libavcdec.a and installs headers under
# $OPENENTUNE_PREFIX/include/libavc.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
if [ -z "${OPENENTUNE_ROOT:-}" ]; then
    . "$ROOT/scripts/env.sh"
fi

: "${OPENENTUNE_TP:?source scripts/env.sh first}"
: "${OPENENTUNE_BUILD:?source scripts/env.sh first}"
: "${OPENENTUNE_PREFIX:?source scripts/env.sh first}"

SRC=${LIBAVC_SRC:-$OPENENTUNE_TP/libavc}
COMPAT=${LIBAVC_COMPAT:-$ROOT/libs/libavc-compat}
BUILD=${LIBAVC_BUILD:-$OPENENTUNE_BUILD/libavc-arm}
PREFIX=$OPENENTUNE_PREFIX

CC=${CC:-ntoarmv7-gcc}
AR=${AR:-ntoarmv7-ar}

if [ ! -f "$SRC/decoder/ih264d_api.c" ]; then
    echo "ERROR: libavc source not found at $SRC (run scripts/fetch-deps.sh)" >&2
    exit 1
fi

# CFLAGS="-march=armv7-a -mfpu=neon -mfloat-abi=softfp -O3 -fno-strict-aliasing"
# DA01 (DM814X) target: single Cortex-A8, no VFPv4/FMA. If any hand-written
# NEON .s kernel below actually needs a VFPv4-only instruction, this makes
# the assembler reject it at build time instead of faulting on real
# hardware -- see docs/da01-notes.md.
CFLAGS="-mcpu=cortex-a8 -mtune=cortex-a8 -mfpu=neon -mfloat-abi=softfp -O3 -fomit-frame-pointer"
DEFS="-DARMV7 -DDEFAULT_ARCH=D_ARCH_ARM_A9Q -DMD5_DISABLE ${EXTRA_DEFS:-}"
INCS="-I$COMPAT -I$SRC -I$SRC/common -I$SRC/common/arm -I$SRC/decoder -I$SRC/decoder/arm"

mkdir -p "$BUILD/obj" "$PREFIX/lib" "$PREFIX/include/libavc"

COMMON_C="
common/ih264_buf_mgr.c
common/ih264_cabac_tables.c
common/ih264_cavlc_tables.c
common/ih264_chroma_intra_pred_filters.c
common/ih264_common_tables.c
common/ih264_deblk_edge_filters.c
common/ih264_deblk_tables.c
common/ih264_disp_mgr.c
common/ih264_dpb_mgr.c
common/ih264_ihadamard_scaling.c
common/ih264_inter_pred_filters.c
common/ih264_iquant_itrans_recon.c
common/ih264_list.c
common/ih264_luma_intra_pred_filters.c
common/ih264_mem_fns.c
common/ih264_padding.c
common/ih264_resi_trans_quant.c
common/ih264_trans_data.c
common/ih264_weighted_pred.c
common/ithread.c
"

DEC_C="
decoder/ih264d_api.c
decoder/ih264d_bitstrm.c
decoder/ih264d_cabac.c
decoder/ih264d_cabac_init_tables.c
decoder/ih264d_compute_bs.c
decoder/ih264d_deblocking.c
decoder/ih264d_dpb_mgr.c
decoder/ih264d_format_conv.c
decoder/ih264d_function_selector_generic.c
decoder/ih264d_inter_pred.c
decoder/ih264d_mb_utils.c
decoder/ih264d_mvpred.c
decoder/ih264d_nal.c
decoder/ih264d_parse_bslice.c
decoder/ih264d_parse_cabac.c
decoder/ih264d_parse_cavlc.c
decoder/ih264d_parse_headers.c
decoder/ih264d_parse_islice.c
decoder/ih264d_parse_mb_header.c
decoder/ih264d_parse_pslice.c
decoder/ih264d_parse_slice.c
decoder/ih264d_process_bslice.c
decoder/ih264d_process_intra_mb.c
decoder/ih264d_process_pslice.c
decoder/ih264d_quant_scaling.c
decoder/ih264d_sei.c
decoder/ih264d_tables.c
decoder/ih264d_thread_compute_bs.c
decoder/ih264d_thread_parse_decode.c
decoder/ih264d_utils.c
decoder/ih264d_vui.c
decoder/arm/ih264d_function_selector.c
decoder/arm/ih264d_function_selector_a9q.c
"

COMMON_ASM="
common/arm/ih264_deblk_chroma_a9.s
common/arm/ih264_deblk_luma_a9.s
common/arm/ih264_default_weighted_pred_a9q.s
common/arm/ih264_ihadamard_scaling_a9.s
common/arm/ih264_inter_pred_chroma_a9q.s
common/arm/ih264_inter_pred_filters_luma_horz_a9q.s
common/arm/ih264_inter_pred_filters_luma_vert_a9q.s
common/arm/ih264_inter_pred_luma_bilinear_a9q.s
common/arm/ih264_inter_pred_luma_copy_a9q.s
common/arm/ih264_inter_pred_luma_horz_hpel_vert_hpel_a9q.s
common/arm/ih264_inter_pred_luma_horz_hpel_vert_qpel_a9q.s
common/arm/ih264_inter_pred_luma_horz_qpel_a9q.s
common/arm/ih264_inter_pred_luma_horz_qpel_vert_hpel_a9q.s
common/arm/ih264_inter_pred_luma_horz_qpel_vert_qpel_a9q.s
common/arm/ih264_inter_pred_luma_vert_qpel_a9q.s
common/arm/ih264_intra_pred_chroma_a9q.s
common/arm/ih264_intra_pred_luma_16x16_a9q.s
common/arm/ih264_intra_pred_luma_4x4_a9q.s
common/arm/ih264_intra_pred_luma_8x8_a9q.s
common/arm/ih264_iquant_itrans_recon_a9.s
common/arm/ih264_iquant_itrans_recon_dc_a9.s
common/arm/ih264_mem_fns_neon.s
common/arm/ih264_padding_neon.s
common/arm/ih264_resi_trans_quant_a9.s
common/arm/ih264_weighted_bi_pred_a9q.s
common/arm/ih264_weighted_pred_a9q.s
"

OBJS=""
compile() {
    src=$1
    obj=$BUILD/obj/$(echo "$src" | tr '/' '_' | sed 's/\.\(c\|s\)$/.o/')
    if [ ! -f "$obj" ] || [ "$SRC/$src" -nt "$obj" ]; then
        echo "CC $src"
        $CC $CFLAGS $DEFS $INCS -c -o "$obj" "$SRC/$src"
    fi
    OBJS="$OBJS $obj"
}

for f in $COMMON_C $DEC_C; do compile "$f"; done

# QNX 6.5 libc has no strnlen().
echo "CC compat.c"
$CC $CFLAGS $DEFS $INCS -c -o "$BUILD/obj/compat.o" "$COMPAT/compat.c"
OBJS="$OBJS $BUILD/obj/compat.o"
for f in $COMMON_ASM; do compile "$f"; done

rm -f "$PREFIX/lib/libavcdec.a"
$AR rcs "$PREFIX/lib/libavcdec.a" $OBJS

# Install the public headers the app needs.
for h in decoder/ih264d.h decoder/iv.h decoder/ivd.h \
         common/ih264_typedefs.h common/ih264_macros.h \
         common/ih264_platform_macros.h common/ithread.h; do
    [ -f "$SRC/$h" ] && cp "$SRC/$h" "$PREFIX/include/libavc/"
done

echo "built $PREFIX/lib/libavcdec.a"
ls -l "$PREFIX/lib/libavcdec.a"
