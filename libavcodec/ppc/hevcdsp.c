/*
 * SIMD-optimized IDCT functions for HEVC decoding
 * Copyright (c) Alexandra Hajkova
 *
 * This file is part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include "config.h"

#include "libavutil/attributes.h"
#include "libavutil/common.h"
#include "libavutil/cpu.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/ppc/cpu.h"
#include "libavutil/ppc/util_altivec.h"
#include "libavutil/thread.h"

#include "libavcodec/hevc/dsp.h"
#include "vmx128.h"

/* VMX128 (Xenon) lacks the integer vector multiplies this code uses. */
#if HAVE_ALTIVEC && !HAVE_VMX128
static const vec_s16 trans4[4] = {
    { 64,  64, 64,  64, 64,  64, 64,  64 },
    { 83,  36, 83,  36, 83,  36, 83,  36 },
    { 64, -64, 64, -64, 64, -64, 64, -64 },
    { 36, -83, 36, -83, 36, -83, 36, -83 },
};

static const vec_u8 mask[2] = {
    { 0x00, 0x01, 0x08, 0x09, 0x10, 0x11, 0x18, 0x19, 0x02, 0x03, 0x0A, 0x0B, 0x12, 0x13, 0x1A, 0x1B },
    { 0x04, 0x05, 0x0C, 0x0D, 0x14, 0x15, 0x1C, 0x1D, 0x06, 0x07, 0x0E, 0x0F, 0x16, 0x17, 0x1E, 0x1F },
};

static av_always_inline void transform4x4(vec_s16 src_01, vec_s16 src_23,
                                          vec_s32 res[4], const int shift,
                                          int16_t *coeffs)
{
    vec_s16 src_02, src_13;
    vec_s32 zero = vec_splat_s32(0);
    vec_s32 e0, o0, e1, o1;
    vec_s32 add;

    src_13 = vec_mergel(src_01, src_23);
    src_02 = vec_mergeh(src_01, src_23);

    e0 = vec_msums(src_02, trans4[0], zero);
    o0 = vec_msums(src_13, trans4[1], zero);
    e1 = vec_msums(src_02, trans4[2], zero);
    o1 = vec_msums(src_13, trans4[3], zero);

    switch(shift) {
    case  7: add = vec_sl(vec_splat_s32(1), vec_splat_u32( 7 - 1)); break;
    case 10: add = vec_sl(vec_splat_s32(1), vec_splat_u32(10 - 1)); break;
    case 12: add = vec_sl(vec_splat_s32(1), vec_splat_u32(12 - 1)); break;
    default: abort();
    }

    e0 = vec_add(e0, add);
    e1 = vec_add(e1, add);

    res[0] = vec_add(e0, o0);
    res[1] = vec_add(e1, o1);
    res[2] = vec_sub(e1, o1);
    res[3] = vec_sub(e0, o0);
}

static av_always_inline void scale(vec_s32 res[4], vec_s16 res_packed[2],
                                   const int shift)
{
    int i;
    vec_u32 v_shift;

    switch(shift) {
    case  7: v_shift = vec_splat_u32(7) ; break;
    case 10: v_shift = vec_splat_u32(10); break;
    case 12: v_shift = vec_splat_u32(12); break;
    default: abort();
    }

    for (i = 0; i < 4; i++)
        res[i] = vec_sra(res[i], v_shift);

    // clip16
    res_packed[0] = vec_packs(res[0], res[1]);
    res_packed[1] = vec_packs(res[2], res[3]);
}

#define FUNCDECL(a, depth) a ## _ ## depth ## _altivec
#define FUNC(a, b) FUNCDECL(a, b)

#define BIT_DEPTH 8
#include "hevcdsp_template.c"
#undef BIT_DEPTH

#define BIT_DEPTH 10
#include "hevcdsp_template.c"
#undef BIT_DEPTH
#endif /* HAVE_ALTIVEC && !HAVE_VMX128 */

#if HAVE_VMX128
/*
 * HEVC motion compensation for 8-bit video on the Xbox 360's processor
 * (VMX128), where the C templates' code is slow: each tap is a multiply by a
 * filter coefficient loaded from a table, an 11-cycle mullw that holds the
 * next multiply until it is done, and the hv intermediate is int16_t, which
 * GCC loads with lha, microcoded at some 20 cycles.  Here each filter phase
 * has its own code, its taps as shifts and adds, the intermediate is int32_t,
 * and the bi-predicted int16_t samples are read two at a time with one
 * 32-bit load.  The results are bit-exact with the templates'.
 */

enum { MC_FROM_H, MC_FROM_V, MC_FROM_TMP };
enum { MC_TO_TMP, MC_TO_PUT, MC_TO_UNI, MC_TO_UNI_W, MC_TO_BI, MC_TO_BI_W };

#define MC_M5(v)  (((v) << 2) + (v))
#define MC_M6(v)  (((v) << 2) + ((v) << 1))
#define MC_M10(v) (((v) << 3) + ((v) << 1))
#define MC_M11(v) (((v) << 3) + ((v) << 1) + (v))
#define MC_M17(v) (((v) << 4) + (v))
#define MC_M28(v) (((v) << 5) - ((v) << 2))
#define MC_M36(v) (((v) << 5) + ((v) << 2))
#define MC_M40(v) (((v) << 5) + ((v) << 3))
#define MC_M46(v) (((v) << 5) + ((v) << 4) - ((v) << 1))
#define MC_M54(v) (((v) << 6) - ((v) << 3) - ((v) << 1))
#define MC_M58(v) (((v) << 6) - ((v) << 2) - ((v) << 1))

/* ff_hevc_qpel_filters[1..3] */
static av_always_inline int mc_qpel_taps(const int ph, int a, int b, int c, int d,
                                         int e, int f, int g, int h)
{
    switch (ph) {
    case 1:  return MC_M58(d) + MC_M17(e) + (b << 2) + g - a - MC_M10(c) - MC_M5(f);
    case 2:  return MC_M40(d + e) + ((b + g) << 2) - (a + h) - MC_M11(c + f);
    default: return MC_M58(e) + MC_M17(d) + (g << 2) + b - h - MC_M10(f) - MC_M5(c);
    }
}

/* ff_hevc_epel_filters[1..7] */
static av_always_inline int mc_epel_taps(const int ph, int a, int b, int c, int d)
{
    switch (ph) {
    case 1:  return MC_M58(b) + MC_M10(c) - ((a + d) << 1);
    case 2:  return MC_M54(b) + (c << 4) - (a << 2) - (d << 1);
    case 3:  return MC_M46(b) + MC_M28(c) - MC_M6(a) - (d << 2);
    case 4:  return MC_M36(b + c) - ((a + d) << 2);
    case 5:  return MC_M28(b) + MC_M46(c) - (a << 2) - MC_M6(d);
    case 6:  return (b << 4) + MC_M54(c) - (a << 1) - (d << 2);
    default: return MC_M10(b) + MC_M58(c) - ((a + d) << 1);
    }
}

static av_always_inline int mc_filter_u8(const int luma, const int ph,
                                         const uint8_t *s, ptrdiff_t st)
{
    if (luma)
        return mc_qpel_taps(ph, s[-3 * st], s[-2 * st], s[-st], s[0],
                            s[st], s[2 * st], s[3 * st], s[4 * st]);
    return mc_epel_taps(ph, s[-st], s[0], s[st], s[2 * st]);
}

static av_always_inline int mc_filter_u16(const int luma, const int ph,
                                          const uint16_t *s, ptrdiff_t st)
{
    if (luma)
        return mc_qpel_taps(ph, s[-3 * st], s[-2 * st], s[-st], s[0],
                            s[st], s[2 * st], s[3 * st], s[4 * st]);
    return mc_epel_taps(ph, s[-st], s[0], s[st], s[2 * st]);
}

static av_always_inline int mc_filter_s32(const int luma, const int ph,
                                          const int32_t *s, ptrdiff_t st)
{
    if (luma)
        return mc_qpel_taps(ph, s[-3 * st], s[-2 * st], s[-st], s[0],
                            s[st], s[2 * st], s[3 * st], s[4 * st]);
    return mc_epel_taps(ph, s[-st], s[0], s[st], s[2 * st]);
}

/* The picture's sample at src (x pixels on) at bd bits, filtered along st pixels: 8 bits a byte, more 16 bits. */
static av_always_inline int mc_filter_px(const int bd, const int luma, const int ph,
                                         const uint8_t *src, int x, ptrdiff_t st)
{
    if (bd == 8)
        return mc_filter_u8(luma, ph, src + x, st);
    return mc_filter_u16(luma, ph, (const uint16_t *)src + x, st) >> (bd - 8);
}

static av_always_inline void mc_store(const int bd, uint8_t *dst, int x, int v)
{
    if (bd == 8)
        dst[x] = av_clip_uint8(v);
    else
        ((uint16_t *)dst)[x] = av_clip_uintp2(v, bd);
}

#define MC_PARAMS uint8_t *dst, ptrdiff_t dststride, int16_t *dst16, int32_t *dst32, \
                  const uint8_t *src, const int32_t *tmp, ptrdiff_t srcstride,      \
                  const int16_t *src2, int height, int width,                       \
                  int denom, int wx0, int wx1, int ox
#define MC_ARGS dst, dststride, dst16, dst32, src, tmp, srcstride, src2, height, width, \
                denom, wx0, wx1, ox

/*
 * One pass of one filter phase over a block, two samples at a time (every
 * width is even): from the source's rows (h) or columns (v) or the hv
 * intermediate, to the intermediate, an int16_t block (put) or the picture
 * (uni, uni_w, bi, bi_w), as the templates compute them at bd bits (8 or 10;
 * more than 8 are 16-bit samples). The strides are in samples.
 */
static av_always_inline void mc_block(const int bd, const int luma, const int ph, const int from,
                                      const int to, MC_PARAMS)
{
    const int px = bd > 8 ? 2 : 1;            /* bytes a sample */
    const int shift_u = 14 - bd;              /* uni */
    const int round_u = 1 << (shift_u - 1);
    const int shift_b = 15 - bd;              /* bi */
    const int round_b = 1 << (shift_b - 1);
    const int shift_w = denom + 14 - bd;      /* uni_w; bi_w's log2Wd */
    const int round_w = 1 << (shift_w - 1);
    const int ox_w = ox * (1 << (bd - 8));
    const int round_bw = (ox_w + 1) << shift_w; /* bi_w */

    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x += 2) {
            int v0, v1, s0 = 0, s1 = 0;

            if (from == MC_FROM_H) {
                v0 = mc_filter_px(bd, luma, ph, src, x, 1);
                v1 = mc_filter_px(bd, luma, ph, src, x + 1, 1);
            } else if (from == MC_FROM_V) {
                v0 = mc_filter_px(bd, luma, ph, src, x, srcstride);
                v1 = mc_filter_px(bd, luma, ph, src, x + 1, srcstride);
            } else {
                v0 = mc_filter_s32(luma, ph, tmp + x, MAX_PB_SIZE) >> 6;
                v1 = mc_filter_s32(luma, ph, tmp + x + 1, MAX_PB_SIZE) >> 6;
            }

            if (to == MC_TO_BI || to == MC_TO_BI_W) {
                const uint32_t w = AV_RN32A(src2 + x);
#if HAVE_BIGENDIAN
                s0 = (int32_t)w >> 16;
                s1 = (int16_t)w;
#else
                s0 = (int16_t)w;
                s1 = (int32_t)w >> 16;
#endif
            }

            switch (to) {
            case MC_TO_TMP:
                dst32[x]     = v0;
                dst32[x + 1] = v1;
                break;
            case MC_TO_PUT:
                dst16[x]     = v0;
                dst16[x + 1] = v1;
                break;
            case MC_TO_UNI:
                mc_store(bd, dst, x,     (v0 + round_u) >> shift_u);
                mc_store(bd, dst, x + 1, (v1 + round_u) >> shift_u);
                break;
            case MC_TO_UNI_W:
                mc_store(bd, dst, x,     ((v0 * wx0 + round_w) >> shift_w) + ox_w);
                mc_store(bd, dst, x + 1, ((v1 * wx0 + round_w) >> shift_w) + ox_w);
                break;
            case MC_TO_BI:
                mc_store(bd, dst, x,     (v0 + s0 + round_b) >> shift_b);
                mc_store(bd, dst, x + 1, (v1 + s1 + round_b) >> shift_b);
                break;
            case MC_TO_BI_W:
                mc_store(bd, dst, x,     (v0 * wx1 + s0 * wx0 + round_bw) >> (shift_w + 1));
                mc_store(bd, dst, x + 1, (v1 * wx1 + s1 * wx0 + round_bw) >> (shift_w + 1));
                break;
            }
        }
        if (from == MC_FROM_TMP)
            tmp += MAX_PB_SIZE;
        else
            src += srcstride * px;
        if (to == MC_TO_TMP)
            dst32 += MAX_PB_SIZE;
        else if (to == MC_TO_PUT)
            dst16 += MAX_PB_SIZE;
        else
            dst += dststride * px;
        if (to == MC_TO_BI || to == MC_TO_BI_W)
            src2 += MAX_PB_SIZE;
    }
}

/* mc_block with the phase, known only at run time, made a constant. */
static av_always_inline void mc_pass(const int bd, const int luma, int ph, const int from,
                                     const int to, MC_PARAMS)
{
    if (luma) {
        switch (ph) {
        case 1:  mc_block(bd, 1, 1, from, to, MC_ARGS); break;
        case 2:  mc_block(bd, 1, 2, from, to, MC_ARGS); break;
        default: mc_block(bd, 1, 3, from, to, MC_ARGS); break;
        }
    } else {
        switch (ph) {
        case 1:  mc_block(bd, 0, 1, from, to, MC_ARGS); break;
        case 2:  mc_block(bd, 0, 2, from, to, MC_ARGS); break;
        case 3:  mc_block(bd, 0, 3, from, to, MC_ARGS); break;
        case 4:  mc_block(bd, 0, 4, from, to, MC_ARGS); break;
        case 5:  mc_block(bd, 0, 5, from, to, MC_ARGS); break;
        case 6:  mc_block(bd, 0, 6, from, to, MC_ARGS); break;
        default: mc_block(bd, 0, 7, from, to, MC_ARGS); break;
        }
    }
}

/* Both passes: rows into the int32_t intermediate, then its columns. */
static av_always_inline void mc_hv(const int bd, const int luma, int mx, int my, const int to, MC_PARAMS)
{
    const int before = luma ? 3 : 1, extra = luma ? 7 : 3;
    int32_t tmp_array[(MAX_PB_SIZE + 7) * MAX_PB_SIZE];

    mc_pass(bd, luma, mx, MC_FROM_H, MC_TO_TMP, NULL, 0, NULL, tmp_array,
            src - before * srcstride * (bd > 8 ? 2 : 1), NULL, srcstride, NULL, height + extra, width,
            0, 0, 0, 0);
    mc_pass(bd, luma, my, MC_FROM_TMP, to, dst, dststride, dst16, NULL,
            NULL, tmp_array + before * MAX_PB_SIZE, 0, src2, height, width,
            denom, wx0, wx1, ox);
}

#define MC_DIR(bd, luma, dir, to, mx, my, ...)                                   \
    do {                                                                         \
        if (dir == MC_FROM_H)                                                    \
            mc_pass(bd, luma, mx, MC_FROM_H, to, __VA_ARGS__);                   \
        else if (dir == MC_FROM_V)                                               \
            mc_pass(bd, luma, my, MC_FROM_V, to, __VA_ARGS__);                   \
        else                                                                     \
            mc_hv(bd, luma, mx, my, to, __VA_ARGS__);                            \
    } while (0)

/* The functions for bd bits; FFmpeg passes strides in bytes, which become samples here. */
#define MC_FUNCS(bd, pel, luma, dir, d)                                                     \
static void put_hevc_##pel##_##d##_##bd##_xenon(int16_t *dst, const uint8_t *src,           \
                                           ptrdiff_t srcstride, int height,                 \
                                           intptr_t mx, intptr_t my, int width)             \
{                                                                                           \
    MC_DIR(bd, luma, dir, MC_TO_PUT, mx, my, NULL, 0, dst, NULL, src, NULL,                 \
           srcstride / (bd > 8 ? 2 : 1), NULL, height, width, 0, 0, 0, 0);                  \
}                                                                                           \
static void put_hevc_##pel##_uni_##d##_##bd##_xenon(uint8_t *dst, ptrdiff_t dststride,      \
                                               const uint8_t *src, ptrdiff_t srcstride,     \
                                               int height, intptr_t mx, intptr_t my,        \
                                               int width)                                   \
{                                                                                           \
    MC_DIR(bd, luma, dir, MC_TO_UNI, mx, my, dst, dststride / (bd > 8 ? 2 : 1), NULL, NULL, \
           src, NULL, srcstride / (bd > 8 ? 2 : 1), NULL, height, width, 0, 0, 0, 0);       \
}                                                                                           \
static void put_hevc_##pel##_uni_w_##d##_##bd##_xenon(uint8_t *dst, ptrdiff_t dststride,    \
                                                 const uint8_t *src, ptrdiff_t srcstride,   \
                                                 int height, int denom, int wx, int ox,     \
                                                 intptr_t mx, intptr_t my, int width)       \
{                                                                                           \
    MC_DIR(bd, luma, dir, MC_TO_UNI_W, mx, my, dst, dststride / (bd > 8 ? 2 : 1), NULL,     \
           NULL, src, NULL, srcstride / (bd > 8 ? 2 : 1), NULL, height, width, denom, wx,   \
           0, ox);                                                                          \
}                                                                                           \
static void put_hevc_##pel##_bi_##d##_##bd##_xenon(uint8_t *dst, ptrdiff_t dststride,       \
                                              const uint8_t *src, ptrdiff_t srcstride,      \
                                              const int16_t *src2, int height,              \
                                              intptr_t mx, intptr_t my, int width)          \
{                                                                                           \
    MC_DIR(bd, luma, dir, MC_TO_BI, mx, my, dst, dststride / (bd > 8 ? 2 : 1), NULL, NULL,  \
           src, NULL, srcstride / (bd > 8 ? 2 : 1), src2, height, width, 0, 0, 0, 0);       \
}                                                                                           \
static void put_hevc_##pel##_bi_w_##d##_##bd##_xenon(uint8_t *dst, ptrdiff_t dststride,     \
                                                const uint8_t *src, ptrdiff_t srcstride,    \
                                                const int16_t *src2, int height, int denom, \
                                                int wx0, int wx1, int ox,                   \
                                                intptr_t mx, intptr_t my, int width)        \
{                                                                                           \
    MC_DIR(bd, luma, dir, MC_TO_BI_W, mx, my, dst, dststride / (bd > 8 ? 2 : 1), NULL,      \
           NULL, src, NULL, srcstride / (bd > 8 ? 2 : 1), src2, height, width, denom, wx0,  \
           wx1, ox);                                                                        \
}

#define MC_FUNCS_BD(bd)                    \
    MC_FUNCS(bd, qpel, 1, MC_FROM_H,   h)  \
    MC_FUNCS(bd, qpel, 1, MC_FROM_V,   v)  \
    MC_FUNCS(bd, qpel, 1, MC_FROM_TMP, hv) \
    MC_FUNCS(bd, epel, 0, MC_FROM_H,   h)  \
    MC_FUNCS(bd, epel, 0, MC_FROM_V,   v)  \
    MC_FUNCS(bd, epel, 0, MC_FROM_TMP, hv)

MC_FUNCS_BD(8)
MC_FUNCS_BD(10)

#define MC_SET(bd, pel, v, h, d)                                                \
    for (int i = 0; i < 10; i++) {                                              \
        c->put_hevc_##pel[i][v][h]          = put_hevc_##pel##_##d##_##bd##_xenon;       \
        c->put_hevc_##pel##_uni[i][v][h]    = put_hevc_##pel##_uni_##d##_##bd##_xenon;   \
        c->put_hevc_##pel##_uni_w[i][v][h]  = put_hevc_##pel##_uni_w_##d##_##bd##_xenon; \
        c->put_hevc_##pel##_bi[i][v][h]     = put_hevc_##pel##_bi_##d##_##bd##_xenon;    \
        c->put_hevc_##pel##_bi_w[i][v][h]   = put_hevc_##pel##_bi_w_##d##_##bd##_xenon;  \
    }

#define MC_SET_BD(bd)                \
    MC_SET(bd, qpel, 0, 1, h)        \
    MC_SET(bd, qpel, 1, 0, v)        \
    MC_SET(bd, qpel, 1, 1, hv)       \
    MC_SET(bd, epel, 0, 1, h)        \
    MC_SET(bd, epel, 1, 0, v)        \
    MC_SET(bd, epel, 1, 1, hv)

static av_cold void hevc_dsp_init_xenon(HEVCDSPContext *c, const int bit_depth)
{
    if (bit_depth == 8) {
        MC_SET_BD(8)
    } else if (bit_depth == 10) {
        MC_SET_BD(10)
    }
}

/*
 * The same in VMX128, eight samples a vector, for the blocks whose width is a
 * multiple of 8 and the put, uni and bi paths (the weighted ones stay in C).
 * VMX128 has none of AltiVec's integer vector multiplies, so the taps are
 * shifts, adds and subtracts as above: in 16-bit lanes from the picture,
 * whose sums fit them, and in 32-bit lanes from the hv intermediate.  A bi
 * sum that overflows 16 bits saturates, which clips to the same 0 or 255 as
 * the templates' clip of the exact sum.
 */
#if HAVE_ALTIVEC
#define VMX_SLH(v, n) vec_sl(v, vec_splat_u16(n))
#define VMX_SLW(v, n) vec_sl(v, vec_splat_u32(n))

#define VMX_M5(SL, v)  vec_add(SL(v, 2), v)
#define VMX_M6(SL, v)  vec_add(SL(v, 2), SL(v, 1))
#define VMX_M10(SL, v) vec_add(SL(v, 3), SL(v, 1))
#define VMX_M11(SL, v) vec_add(vec_add(SL(v, 3), SL(v, 1)), v)
#define VMX_M17(SL, v) vec_add(SL(v, 4), v)
#define VMX_M28(SL, v) vec_sub(SL(v, 5), SL(v, 2))
#define VMX_M36(SL, v) vec_add(SL(v, 5), SL(v, 2))
#define VMX_M40(SL, v) vec_add(SL(v, 5), SL(v, 3))
#define VMX_M46(SL, v) vec_sub(vec_add(SL(v, 5), SL(v, 4)), SL(v, 1))
#define VMX_M54(SL, v) vec_sub(vec_sub(SL(v, 6), SL(v, 3)), SL(v, 1))
#define VMX_M58(SL, v) vec_sub(vec_sub(SL(v, 6), SL(v, 2)), SL(v, 1))

#define VMX_TAPS(T, SL, sfx)                                                                \
static av_always_inline T vmx_qpel_##sfx(const int ph, T a, T b, T c, T d,                 \
                                         T e, T f, T g, T h)                               \
{                                                                                           \
    switch (ph) {                                                                           \
    case 1:                                                                                 \
        return vec_sub(vec_sub(vec_add(vec_add(VMX_M58(SL, d), VMX_M17(SL, e)),             \
                                       vec_add(SL(b, 2), g)),                               \
                               vec_add(a, VMX_M10(SL, c))), VMX_M5(SL, f));                 \
    case 2:                                                                                 \
        return vec_sub(vec_add(VMX_M40(SL, vec_add(d, e)), SL(vec_add(b, g), 2)),           \
                       vec_add(vec_add(a, h), VMX_M11(SL, vec_add(c, f))));                 \
    default:                                                                                \
        return vec_sub(vec_sub(vec_add(vec_add(VMX_M58(SL, e), VMX_M17(SL, d)),             \
                                       vec_add(SL(g, 2), b)),                               \
                               vec_add(h, VMX_M10(SL, f))), VMX_M5(SL, c));                 \
    }                                                                                       \
}                                                                                           \
static av_always_inline T vmx_epel_##sfx(const int ph, T a, T b, T c, T d)                 \
{                                                                                           \
    switch (ph) {                                                                           \
    case 1:  return vec_sub(vec_add(VMX_M58(SL, b), VMX_M10(SL, c)), SL(vec_add(a, d), 1)); \
    case 2:  return vec_sub(vec_add(VMX_M54(SL, b), SL(c, 4)),                              \
                            vec_add(SL(a, 2), SL(d, 1)));                                   \
    case 3:  return vec_sub(vec_add(VMX_M46(SL, b), VMX_M28(SL, c)),                        \
                            vec_add(VMX_M6(SL, a), SL(d, 2)));                              \
    case 4:  return vec_sub(VMX_M36(SL, vec_add(b, c)), SL(vec_add(a, d), 2));              \
    case 5:  return vec_sub(vec_add(VMX_M28(SL, b), VMX_M46(SL, c)),                        \
                            vec_add(SL(a, 2), VMX_M6(SL, d)));                              \
    case 6:  return vec_sub(vec_add(SL(b, 4), VMX_M54(SL, c)),                              \
                            vec_add(SL(a, 1), SL(d, 2)));                                   \
    default: return vec_sub(vec_add(VMX_M10(SL, b), VMX_M58(SL, c)), SL(vec_add(a, d), 1)); \
    }                                                                                       \
}

VMX_TAPS(vec_s16, VMX_SLH, h)
VMX_TAPS(vec_s32, VMX_SLW, w)

/* Byte k + i of a vector, i = 0..7, as eight 16-bit lanes (with a zero vector second). */
static const vec_u8 vmx_tap_perm[8] = {
#define VMX_TAP_PERM(k) { 16, k, 16, k + 1, 16, k + 2, 16, k + 3, 16, k + 4, 16, k + 5, 16, k + 6, 16, k + 7 }
    VMX_TAP_PERM(0), VMX_TAP_PERM(1), VMX_TAP_PERM(2), VMX_TAP_PERM(3),
    VMX_TAP_PERM(4), VMX_TAP_PERM(5), VMX_TAP_PERM(6), VMX_TAP_PERM(7),
};

/* Eight pixels from anywhere, as 16-bit lanes. */
static av_always_inline vec_s16 vmx_load8(const uint8_t *p)
{
    const vec_u8 v = vec_perm(vec_ld(0, p), vec_ld(7, p), vec_lvsl(0, p));
    return (vec_s16)vec_mergeh(vec_splat_u8(0), v);
}

/* The first eight bytes of v to p, which is 4-byte aligned. */
static av_always_inline void vmx_store8(uint8_t *p, vec_u8 v)
{
    const vec_u32 r = (vec_u32)vec_perm(v, v, vec_lvsr(0, p));
    vec_ste(r, 0, (uint32_t *)p);
    vec_ste(r, 4, (uint32_t *)p);
}

static av_always_inline vec_s16 vmx_from_tmp(const int luma, const int ph, vec_s16 a, vec_s16 b,
                                             vec_s16 c, vec_s16 d, vec_s16 e, vec_s16 f,
                                             vec_s16 g, vec_s16 h)
{
    const vec_u32 six = vec_splat_u32(6);
    vec_s32 hi, lo;

    if (luma) {
        hi = vmx_qpel_w(ph, vec_unpackh(a), vec_unpackh(b), vec_unpackh(c), vec_unpackh(d),
                        vec_unpackh(e), vec_unpackh(f), vec_unpackh(g), vec_unpackh(h));
        lo = vmx_qpel_w(ph, vec_unpackl(a), vec_unpackl(b), vec_unpackl(c), vec_unpackl(d),
                        vec_unpackl(e), vec_unpackl(f), vec_unpackl(g), vec_unpackl(h));
    } else {
        hi = vmx_epel_w(ph, vec_unpackh(a), vec_unpackh(b), vec_unpackh(c), vec_unpackh(d));
        lo = vmx_epel_w(ph, vec_unpackl(a), vec_unpackl(b), vec_unpackl(c), vec_unpackl(d));
    }
    return vec_packs(vec_sra(hi, six), vec_sra(lo, six));
}

/* An output row of eight samples, as mc_block's. */
static av_always_inline void vmx_out(const int to, vec_s16 v, uint8_t *dst, int16_t *dst16,
                                     const int16_t *src2, vec_f wk, vec_f wo)
{
    const vec_s16 one = vec_splat_s16(1);
    vec_s16 r;

    switch (to) {
    case MC_TO_TMP:
    case MC_TO_PUT:
        vec_st(v, 0, dst16);
        return;
    case MC_TO_UNI:
        r = vec_sra(vec_add(v, vec_sl(one, vec_splat_u16(5))), vec_splat_u16(6));
        break;
    case MC_TO_UNI_W:
        /* ((v * wx + (1 << (shift - 1))) >> shift) + ox, in floats (put_hevc_uni_w_vmx):
         * v * wx / 2^shift + ox + 0.5, truncated, which floors all but what clips to 0. */
        r = vec_packs(vec_cts(vec_madd(vec_ctf(vec_unpackh(v), 0), wk, wo), 0),
                      vec_cts(vec_madd(vec_ctf(vec_unpackl(v), 0), wk, wo), 0));
        break;
    default: /* MC_TO_BI */
        r = vec_sra(vec_adds(vec_adds(v, vec_ld(0, src2)), vec_sl(one, vec_splat_u16(6))),
                    vec_splat_u16(7));
        break;
    }
    vmx_store8(dst, vec_packsu(r, r));
}

#define VMX_PARAMS uint8_t *dst, ptrdiff_t dststride, int16_t *dst16, const uint8_t *src, \
                   const int16_t *tmp, ptrdiff_t srcstride, const int16_t *src2,          \
                   int height, int width, vec_f wk, vec_f wo
#define VMX_ARGS dst, dststride, dst16, src, tmp, srcstride, src2, height, width, wk, wo

static av_always_inline void vmx_block(const int luma, const int ph, const int from,
                                       const int to, VMX_PARAMS)
{
    const vec_u8 zero = vec_splat_u8(0);

    for (int x = 0; x < width; x += 8) {
        uint8_t *d          = dst + x;
        int16_t *d16        = dst16 + x;
        const int16_t *s2   = src2 + x;

        if (from == MC_FROM_H) {
            const uint8_t *s = src + x - (luma ? 3 : 1);
            for (int y = 0; y < height; y++) {
                const vec_u8 v = vec_perm(vec_ld(0, s), vec_ld(luma ? 14 : 10, s), vec_lvsl(0, s));
#define VMX_TAP(k) (vec_s16)vec_perm(v, zero, vmx_tap_perm[k])
                const vec_s16 r = luma ?
                    vmx_qpel_h(ph, VMX_TAP(0), VMX_TAP(1), VMX_TAP(2), VMX_TAP(3),
                               VMX_TAP(4), VMX_TAP(5), VMX_TAP(6), VMX_TAP(7)) :
                    vmx_epel_h(ph, VMX_TAP(0), VMX_TAP(1), VMX_TAP(2), VMX_TAP(3));
#undef VMX_TAP
                vmx_out(to, r, d, d16, s2, wk, wo);
                s   += srcstride;
                d   += dststride;
                d16 += MAX_PB_SIZE;
                s2  += MAX_PB_SIZE;
            }
        } else if (from == MC_FROM_V) {
            const uint8_t *s = src + x - (luma ? 3 : 1) * srcstride;
            vec_s16 r0, r1, r2, r3 = vec_splat_s16(0), r4 = r3, r5 = r3, r6 = r3;
            r0 = vmx_load8(s);
            r1 = vmx_load8(s + srcstride);
            r2 = vmx_load8(s + 2 * srcstride);
            s += 3 * srcstride;
            if (luma) {
                r3 = vmx_load8(s);
                r4 = vmx_load8(s + srcstride);
                r5 = vmx_load8(s + 2 * srcstride);
                r6 = vmx_load8(s + 3 * srcstride);
                s += 4 * srcstride;
            }
            for (int y = 0; y < height; y++) {
                const vec_s16 n = vmx_load8(s);
                if (luma) {
                    vmx_out(to, vmx_qpel_h(ph, r0, r1, r2, r3, r4, r5, r6, n), d, d16, s2, wk, wo);
                    r0 = r1; r1 = r2; r2 = r3; r3 = r4; r4 = r5; r5 = r6; r6 = n;
                } else {
                    vmx_out(to, vmx_epel_h(ph, r0, r1, r2, n), d, d16, s2, wk, wo);
                    r0 = r1; r1 = r2; r2 = n;
                }
                s   += srcstride;
                d   += dststride;
                d16 += MAX_PB_SIZE;
                s2  += MAX_PB_SIZE;
            }
        } else {
            const int16_t *t = tmp + x - (luma ? 3 : 1) * MAX_PB_SIZE;
            vec_s16 r0, r1, r2, r3 = vec_splat_s16(0), r4 = r3, r5 = r3, r6 = r3;
            r0 = vec_ld(0, t);
            r1 = vec_ld(0, t + MAX_PB_SIZE);
            r2 = vec_ld(0, t + 2 * MAX_PB_SIZE);
            t += 3 * MAX_PB_SIZE;
            if (luma) {
                r3 = vec_ld(0, t);
                r4 = vec_ld(0, t + MAX_PB_SIZE);
                r5 = vec_ld(0, t + 2 * MAX_PB_SIZE);
                r6 = vec_ld(0, t + 3 * MAX_PB_SIZE);
                t += 4 * MAX_PB_SIZE;
            }
            for (int y = 0; y < height; y++) {
                const vec_s16 n = vec_ld(0, t);
                if (luma) {
                    vmx_out(to, vmx_from_tmp(1, ph, r0, r1, r2, r3, r4, r5, r6, n), d, d16, s2, wk, wo);
                    r0 = r1; r1 = r2; r2 = r3; r3 = r4; r4 = r5; r5 = r6; r6 = n;
                } else {
                    vmx_out(to, vmx_from_tmp(0, ph, r0, r1, r2, n, n, n, n, n), d, d16, s2, wk, wo);
                    r0 = r1; r1 = r2; r2 = n;
                }
                t   += MAX_PB_SIZE;
                d   += dststride;
                d16 += MAX_PB_SIZE;
                s2  += MAX_PB_SIZE;
            }
        }
    }
}

static av_always_inline void vmx_pass(const int luma, int ph, const int from,
                                      const int to, VMX_PARAMS)
{
    if (luma) {
        switch (ph) {
        case 1:  vmx_block(1, 1, from, to, VMX_ARGS); break;
        case 2:  vmx_block(1, 2, from, to, VMX_ARGS); break;
        default: vmx_block(1, 3, from, to, VMX_ARGS); break;
        }
    } else {
        switch (ph) {
        case 1:  vmx_block(0, 1, from, to, VMX_ARGS); break;
        case 2:  vmx_block(0, 2, from, to, VMX_ARGS); break;
        case 3:  vmx_block(0, 3, from, to, VMX_ARGS); break;
        case 4:  vmx_block(0, 4, from, to, VMX_ARGS); break;
        case 5:  vmx_block(0, 5, from, to, VMX_ARGS); break;
        case 6:  vmx_block(0, 6, from, to, VMX_ARGS); break;
        default: vmx_block(0, 7, from, to, VMX_ARGS); break;
        }
    }
}

static av_always_inline void vmx_mc(const int luma, const int dir, int mx, int my,
                                    const int to, VMX_PARAMS)
{
    if (dir == MC_FROM_H) {
        vmx_pass(luma, mx, MC_FROM_H, to, VMX_ARGS);
    } else if (dir == MC_FROM_V) {
        vmx_pass(luma, my, MC_FROM_V, to, VMX_ARGS);
    } else {
        const int before = luma ? 3 : 1, extra = luma ? 7 : 3;
        DECLARE_ALIGNED(16, int16_t, tmp_array)[(MAX_PB_SIZE + 7) * MAX_PB_SIZE];

        vmx_pass(luma, mx, MC_FROM_H, MC_TO_TMP, NULL, 0, tmp_array, src - before * srcstride,
                 NULL, srcstride, NULL, height + extra, width, wk, wo);
        vmx_pass(luma, my, MC_FROM_TMP, to, dst, dststride, dst16, NULL,
                 tmp_array + before * MAX_PB_SIZE, 0, src2, height, width, wk, wo);
    }
}

/* The stores of eight bytes need 4-byte alignment, which blocks 8 or more
 * wide have, but fall back to the C above if not. */
/* The weighted prediction's factors as floats: wx / 2^shift, and ox plus a half. */
static av_always_inline void uni_w_factors(int shift, int wx, int ox, vec_f *wk, vec_f *wo)
{
    DECLARE_ALIGNED(16, float, k)[4];
    vec_f v;
    k[0] = (float)wx / (1 << shift);
    k[1] = ox + 0.5f;
    v = vec_ld(0, k);
    *wk = (vec_f)SPLAT_WORD(v, 0);
    *wo = (vec_f)SPLAT_WORD(v, 1);
}

#define VMX_NO_W (vec_f)vec_splat_u32(0), (vec_f)vec_splat_u32(0)

#define VMX_ALIGNED(dst, dststride) !(((uintptr_t)(dst) | (dststride)) & 3)

#define VMX_FUNCS(pel, luma, dir, d)                                                        \
static void put_hevc_##pel##_##d##_8_vmx(int16_t *dst, const uint8_t *src,                  \
                                         ptrdiff_t srcstride, int height,                   \
                                         intptr_t mx, intptr_t my, int width)               \
{                                                                                           \
    vmx_mc(luma, dir, mx, my, MC_TO_PUT, NULL, 0, dst, src, NULL, srcstride, NULL,          \
           height, width, VMX_NO_W);                                                                  \
}                                                                                           \
static void put_hevc_##pel##_uni_##d##_8_vmx(uint8_t *dst, ptrdiff_t dststride,             \
                                             const uint8_t *src, ptrdiff_t srcstride,       \
                                             int height, intptr_t mx, intptr_t my,          \
                                             int width)                                     \
{                                                                                           \
    if (VMX_ALIGNED(dst, dststride))                                                        \
        vmx_mc(luma, dir, mx, my, MC_TO_UNI, dst, dststride, NULL, src, NULL, srcstride,    \
               NULL, height, width, VMX_NO_W);                                                        \
    else                                                                                    \
        put_hevc_##pel##_uni_##d##_8_xenon(dst, dststride, src, srcstride, height,          \
                                           mx, my, width);                                  \
}                                                                                           \
static void put_hevc_##pel##_uni_w_##d##_8_vmx(uint8_t *dst, ptrdiff_t dststride,           \
                                               const uint8_t *src, ptrdiff_t srcstride,     \
                                               int height, int denom, int wx, int ox,       \
                                               intptr_t mx, intptr_t my, int width)         \
{                                                                                           \
    if (VMX_ALIGNED(dst, dststride)) {                                                      \
        vec_f wk, wo;                                                                       \
        uni_w_factors(denom + 6, wx, ox, &wk, &wo);                                         \
        vmx_mc(luma, dir, mx, my, MC_TO_UNI_W, dst, dststride, NULL, src, NULL, srcstride,  \
               NULL, height, width, wk, wo);                                                \
    } else {                                                                                \
        put_hevc_##pel##_uni_w_##d##_8_xenon(dst, dststride, src, srcstride, height,        \
                                             denom, wx, ox, mx, my, width);                 \
    }                                                                                       \
}                                                                                           \
static void put_hevc_##pel##_bi_##d##_8_vmx(uint8_t *dst, ptrdiff_t dststride,              \
                                            const uint8_t *src, ptrdiff_t srcstride,        \
                                            const int16_t *src2, int height,                \
                                            intptr_t mx, intptr_t my, int width)            \
{                                                                                           \
    if (VMX_ALIGNED(dst, dststride))                                                        \
        vmx_mc(luma, dir, mx, my, MC_TO_BI, dst, dststride, NULL, src, NULL, srcstride,     \
               src2, height, width, VMX_NO_W);                                                        \
    else                                                                                    \
        put_hevc_##pel##_bi_##d##_8_xenon(dst, dststride, src, srcstride, src2, height,     \
                                          mx, my, width);                                   \
}

VMX_FUNCS(qpel, 1, MC_FROM_H,   h)
VMX_FUNCS(qpel, 1, MC_FROM_V,   v)
VMX_FUNCS(qpel, 1, MC_FROM_TMP, hv)
VMX_FUNCS(epel, 0, MC_FROM_H,   h)
VMX_FUNCS(epel, 0, MC_FROM_V,   v)
VMX_FUNCS(epel, 0, MC_FROM_TMP, hv)

/* The table's widths are 2, 4, 6, 8, 12, 16, 24, 32, 48 and 64. */
#define VMX_SET(pel, v, h, d)                                                   \
    for (int i = 3; i < 10; i++) {                                              \
        if (i == 4)                                                             \
            continue;                                                           \
        c->put_hevc_##pel[i][v][h]       = put_hevc_##pel##_##d##_8_vmx;        \
        c->put_hevc_##pel##_uni[i][v][h] = put_hevc_##pel##_uni_##d##_8_vmx;    \
        c->put_hevc_##pel##_uni_w[i][v][h] = put_hevc_##pel##_uni_w_##d##_8_vmx; \
        c->put_hevc_##pel##_bi[i][v][h]  = put_hevc_##pel##_bi_##d##_8_vmx;     \
    }

static av_cold void hevc_dsp_init_vmx128(HEVCDSPContext *c, const int bit_depth)
{
    if (bit_depth != 8 || !PPC_ALTIVEC(av_get_cpu_flags()))
        return;
    VMX_SET(qpel, 0, 1, h)
    VMX_SET(qpel, 1, 0, v)
    VMX_SET(qpel, 1, 1, hv)
    VMX_SET(epel, 0, 1, h)
    VMX_SET(epel, 1, 0, v)
    VMX_SET(epel, 1, 1, hv)
}










/*
 * The full-pixel predictions of 8-bit video (no filter: the motion vector a
 * whole number of pixels) in VMX128: to the 14-bit intermediate, copied,
 * weighted, and averaged with another prediction. Blocks 4 pixels wide or
 * more, a multiple of 4, whose rows start 4-byte aligned; the C above
 * otherwise.
 */

/* The C functions, the same for every width. */
static void (*pel_c)(int16_t *, const uint8_t *, ptrdiff_t, int, intptr_t, intptr_t, int);
static void (*pel_uni_c)(uint8_t *, ptrdiff_t, const uint8_t *, ptrdiff_t, int, intptr_t, intptr_t, int);
static void (*pel_uni_w_c)(uint8_t *, ptrdiff_t, const uint8_t *, ptrdiff_t, int, int, int, int,
                               intptr_t, intptr_t, int);
static void (*pel_bi_c)(uint8_t *, ptrdiff_t, const uint8_t *, ptrdiff_t, const int16_t *, int,
                            intptr_t, intptr_t, int);

/* 16 bytes from p, at any alignment. */
static av_always_inline vec_u8 pel_load(const uint8_t *p)
{
    return vec_perm(vec_ld(0, p), vec_ld(15, p), vec_lvsl(0, p));
}

/* The first n (4 or 8) bytes of v to p, 4-byte aligned. */
static av_always_inline void pel_store(uint8_t *p, vec_u8 v, int n)
{
    const vec_u32 r = (vec_u32)vec_perm(v, v, vec_lvsr(0, p));
    vec_ste(r, 0, (uint32_t *)p);
    if (n == 8)
        vec_ste(r, 4, (uint32_t *)p);
}

/* A row's 16-byte pieces then its 8 and 4 left, w a multiple of 4. */
#define PEL_ROW(w, x, n, ...)                      \
    for (int x = 0; x < (w);) {                    \
        const int n = (w) - x >= 16 ? 16 :         \
                      (w) - x >= 8 ? 8 : 4;        \
        __VA_ARGS__                                \
        x += n;                                    \
    }

#define PEL_OK(dst, dststride, width) \
    (!(((uintptr_t)(dst) | (dststride)) & 3) && (width) >= 4 && !((width) & 3))

static void pel_pixels_vmx(int16_t *dst, const uint8_t *src, ptrdiff_t srcstride, int height,
                           intptr_t mx, intptr_t my, int width)
{
    const vec_u8 zero = vec_splat_u8(0);
    const vec_u16 six = vec_splat_u16(6);
    if (((uintptr_t)dst & 15) || (width & 3)) {
        pel_c(dst, src, srcstride, height, mx, my, width);
        return;
    }
    for (int y = 0; y < height; y++) {
        PEL_ROW(width, x, n, {
            const vec_u8 v = pel_load(src + x);
            vec_s16 h = (vec_s16)vec_sl((vec_u16)vec_mergeh(zero, v), six);
            if (n >= 8) {
                vec_st(h, 0, dst + x);
                if (n == 16)
                    vec_st((vec_s16)vec_sl((vec_u16)vec_mergel(zero, v), six), 0, dst + x + 8);
            } else {
                pel_store((uint8_t *)(dst + x), (vec_u8)h, 8);
            }
        })
        src += srcstride;
        dst += MAX_PB_SIZE;
    }
}

static void pel_uni_vmx(uint8_t *dst, ptrdiff_t dststride, const uint8_t *src, ptrdiff_t srcstride,
                        int height, intptr_t mx, intptr_t my, int width)
{
    if (!PEL_OK(dst, dststride, width)) {
        pel_uni_c(dst, dststride, src, srcstride, height, mx, my, width);
        return;
    }
    for (int y = 0; y < height; y++) {
        PEL_ROW(width, x, n, {
            const vec_u8 v = pel_load(src + x);
            if (n == 16 && !((uintptr_t)(dst + x) & 15)) {
                vec_st(v, 0, dst + x);
            } else if (n == 16) {
                pel_store(dst + x, v, 8);
                pel_store(dst + x + 8, vec_sld(v, v, 8), 8);
            } else {
                pel_store(dst + x, v, n);
            }
        })
        src += srcstride;
        dst += dststride;
    }
}

static void pel_bi_vmx(uint8_t *dst, ptrdiff_t dststride, const uint8_t *src, ptrdiff_t srcstride,
                       const int16_t *src2, int height, intptr_t mx, intptr_t my, int width)
{
    const vec_u8 zero = vec_splat_u8(0);
    const vec_u16 six = vec_splat_u16(6), seven = vec_splat_u16(7);
    const vec_s16 round = vec_sl(vec_splat_s16(1), six);
    if (!PEL_OK(dst, dststride, width) || ((uintptr_t)src2 & 15)) {
        pel_bi_c(dst, dststride, src, srcstride, src2, height, mx, my, width);
        return;
    }
    for (int y = 0; y < height; y++) {
        PEL_ROW(width, x, n, {
            /* (src << 6 + src2 + 64) >> 7: a sum past 16 bits only clips to 255 anyway. */
            const vec_u8 v = pel_load(src + x);
            const vec_s16 a = (vec_s16)vec_sl((vec_u16)vec_mergeh(zero, v), six);
            const vec_s16 b = vec_perm(vec_ld(0, src2 + x), vec_ld(15, src2 + x), vec_lvsl(0, src2 + x));
            const vec_s16 l = vec_sra(vec_adds(vec_adds(a, b), round), seven);
            vec_s16 h = l;
            if (n == 16) {
                const vec_s16 a2 = (vec_s16)vec_sl((vec_u16)vec_mergel(zero, v), six);
                h = vec_sra(vec_adds(vec_adds(a2, vec_ld(16, src2 + x)), round), seven);
            }
            {
                const vec_u8 out = vec_packsu(l, h);
                if (n == 16 && !((uintptr_t)(dst + x) & 15)) {
                    vec_st(out, 0, dst + x);
                } else if (n == 16) {
                    pel_store(dst + x, out, 8);
                    pel_store(dst + x + 8, vec_sld(out, out, 8), 8);
                } else {
                    pel_store(dst + x, out, n);
                }
            }
        })
        src  += srcstride;
        dst  += dststride;
        src2 += MAX_PB_SIZE;
    }
}

/* 4 of the 8 pixels of h (half 0 or 1), weighted. */
static av_always_inline vec_s32 pel_w(vec_u16 h, int half, vec_f scale, vec_f offset)
{
    const vec_u16 zero = vec_splat_u16(0);
    const vec_u32 s = (vec_u32)(half ? vec_mergel(zero, h) : vec_mergeh(zero, h));
    return vec_cts(vec_madd(vec_ctf(s, 0), scale, offset), 0);
}

/* ((src << 6) * wx + (1 << (shift - 1))) >> shift, shift being denom + 6, in
 * floats: src * wx / 2^denom, the product 16 bits at most, plus a half,
 * floored; then plus ox, clipped. */
static void pel_uni_w_vmx(uint8_t *dst, ptrdiff_t dststride, const uint8_t *src, ptrdiff_t srcstride,
                          int height, int denom, int wx, int ox, intptr_t mx, intptr_t my, int width)
{
    DECLARE_ALIGNED(16, float, k)[4];
    const vec_u8 zero = vec_splat_u8(0);
    vec_f scale, offset;
    if (!PEL_OK(dst, dststride, width)) {
        pel_uni_w_c(dst, dststride, src, srcstride, height, denom, wx, ox, mx, my, width);
        return;
    }
    /* floor(src * wx / 2^denom + 0.5) + ox is floor(src * wx / 2^denom + ox + 0.5);
     * vec_cts() truncates instead, which differs only below 0, clipped to 0 anyway. */
    k[0] = (float)wx / (1 << denom);
    k[1] = ox + 0.5f;
    {
        const vec_f v = vec_ld(0, k);
        scale  = (vec_f)SPLAT_WORD(v, 0);
        offset = (vec_f)SPLAT_WORD(v, 1);
    }
    for (int y = 0; y < height; y++) {
        PEL_ROW(width, x, n, {
            const vec_u8 v = pel_load(src + x);
            const vec_u16 hh = (vec_u16)vec_mergeh(zero, v), hl = (vec_u16)vec_mergel(zero, v);
            const vec_s16 l = vec_packs(pel_w(hh, 0, scale, offset), pel_w(hh, 1, scale, offset));
            const vec_s16 h = n == 16 ? vec_packs(pel_w(hl, 0, scale, offset), pel_w(hl, 1, scale, offset)) : l;
            const vec_u8 out = vec_packsu(l, h);
            if (n == 16 && !((uintptr_t)(dst + x) & 15)) {
                vec_st(out, 0, dst + x);
            } else if (n == 16) {
                pel_store(dst + x, out, 8);
                pel_store(dst + x + 8, vec_sld(out, out, 8), 8);
            } else {
                pel_store(dst + x, out, n);
            }
        })
        src += srcstride;
        dst += dststride;
    }
}

static av_cold void hevc_pel_init_vmx128(HEVCDSPContext *c, const int bit_depth)
{
    if (bit_depth != 8 || !PPC_ALTIVEC(av_get_cpu_flags()))
        return;
    pel_c       = c->put_hevc_qpel[0][0][0];
    pel_uni_c   = c->put_hevc_qpel_uni[0][0][0];
    pel_uni_w_c = c->put_hevc_qpel_uni_w[0][0][0];
    pel_bi_c    = c->put_hevc_qpel_bi[0][0][0];
    for (int i = 0; i < 10; i++) {
        c->put_hevc_qpel[i][0][0] = c->put_hevc_epel[i][0][0] = pel_pixels_vmx;
        c->put_hevc_qpel_uni[i][0][0] = c->put_hevc_epel_uni[i][0][0] = pel_uni_vmx;
        c->put_hevc_qpel_uni_w[i][0][0] = c->put_hevc_epel_uni_w[i][0][0] = pel_uni_w_vmx;
        c->put_hevc_qpel_bi[i][0][0] = c->put_hevc_epel_bi[i][0][0] = pel_bi_vmx;
    }
}

/*
 * SAO of 8-bit video in VMX128: each pixel's offset looked up with vec_perm
 * from a table of bytes (an 8-bit picture's offsets are within -7 to 7), and
 * added with saturation, which clips. Rows are done 16 pixels at a time, as
 * many as the width rounds up to a multiple of 8: dst is at least 8-aligned.
 */

static void (*sao_band_c)(uint8_t *, const uint8_t *, ptrdiff_t, ptrdiff_t, const int16_t *, int, int, int);
static void (*sao_edge_c)(uint8_t *, const uint8_t *, ptrdiff_t, const int16_t *, int, int, int);

static av_always_inline vec_u8 sao_add(vec_u8 v, vec_s8 off)
{
    const vec_s8 zero = vec_splat_s8(0);
    return vec_subs(vec_adds(v, (vec_u8)vec_max(off, zero)), (vec_u8)vec_max(vec_subs(zero, off), zero));
}

/* The bytes of v for x to x + 15 of a row of width, rounded up to 8. */
static av_always_inline void sao_store(uint8_t *p, vec_u8 v, int left)
{
    if (left > 8) {
        if (!((uintptr_t)p & 15)) {
            vec_st(v, 0, p);
        } else {
            pel_store(p, v, 8);
            pel_store(p + 8, vec_sld(v, v, 8), 8);
        }
    } else {
        pel_store(p, v, 8);
    }
}

static void sao_band_vmx(uint8_t *dst, const uint8_t *src, ptrdiff_t stride_dst, ptrdiff_t stride_src,
                         const int16_t *sao_offset_val, int sao_left_class, int width, int height)
{
    DECLARE_ALIGNED(16, int8_t, table)[32] = { 0 };
    vec_s8 t0, t1;
    const vec_u8 three = vec_splat_u8(3);
    if (((uintptr_t)dst | stride_dst) & 7) {
        sao_band_c(dst, src, stride_dst, stride_src, sao_offset_val, sao_left_class, width, height);
        return;
    }
    for (int k = 0; k < 4; k++)
        table[(k + sao_left_class) & 31] = sao_offset_val[k + 1];
    t0 = vec_ld(0, table);
    t1 = vec_ld(16, table);
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x += 16) {
            const vec_u8 v = pel_load(src + x);
            sao_store(dst + x, sao_add(v, vec_perm(t0, t1, vec_sr(v, three))), width - x);
        }
        dst += stride_dst;
        src += stride_src;
    }
}

static void sao_edge_vmx(uint8_t *dst, const uint8_t *src, ptrdiff_t stride_dst, const int16_t *sao_offset_val,
                         int eo, int width, int height)
{
    static const int8_t pos[4][2][2] = {
        { { -1,  0 }, {  1, 0 } },
        { {  0, -1 }, {  0, 1 } },
        { { -1, -1 }, {  1, 1 } },
        { {  1, -1 }, { -1, 1 } },
    };
    const ptrdiff_t stride_src = 2 * MAX_PB_SIZE + AV_INPUT_BUFFER_PADDING_SIZE;
    const ptrdiff_t a = pos[eo][0][0] + pos[eo][0][1] * stride_src, b = pos[eo][1][0] + pos[eo][1][1] * stride_src;
    DECLARE_ALIGNED(16, int8_t, table)[16] = { 0 };
    const vec_s8 two = vec_splat_s8(2);
    vec_s8 t;
    if ((((uintptr_t)dst | stride_dst) & 7) || ((uintptr_t)src & 15)) {
        sao_edge_c(dst, src, stride_dst, sao_offset_val, eo, width, height);
        return;
    }
    /* By 2 plus the two signs: edge_idx's order. */
    table[0] = sao_offset_val[1];
    table[1] = sao_offset_val[2];
    table[2] = sao_offset_val[0];
    table[3] = sao_offset_val[3];
    table[4] = sao_offset_val[4];
    t = vec_ld(0, table);
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x += 16) {
            const vec_u8 c = vec_ld(x, src), pa = pel_load(src + x + a), pb = pel_load(src + x + b);
            /* The sign of c - n: the mask of n > c (-1) less that of c > n. */
            const vec_s8 sa = vec_sub((vec_s8)vec_cmpgt(pa, c), (vec_s8)vec_cmpgt(c, pa));
            const vec_s8 sb = vec_sub((vec_s8)vec_cmpgt(pb, c), (vec_s8)vec_cmpgt(c, pb));
            const vec_u8 index = (vec_u8)vec_add(vec_add(sa, sb), two);
            sao_store(dst + x, sao_add(c, vec_perm(t, t, index)), width - x);
        }
        src += stride_src;
        dst += stride_dst;
    }
}

static av_cold void hevc_sao_init_vmx128(HEVCDSPContext *c, const int bit_depth)
{
    if (bit_depth != 8 || !PPC_ALTIVEC(av_get_cpu_flags()))
        return;
    sao_band_c = c->sao_band_filter[0];
    sao_edge_c = c->sao_edge_filter[0];
    for (int i = 0; i < 5; i++) {
        c->sao_band_filter[i] = sao_band_vmx;
        c->sao_edge_filter[i] = sao_edge_vmx;
    }
}

/*
 * The luma deblocking of 8-bit video in VMX128: the 8 lines across an edge (two
 * segments of 4, each with its own tc and no_p, no_q) as the 8 halfwords of
 * vectors p3 to q3. The decisions the C function makes from lines 0 and 3 of a
 * segment are made for every line, then taken from those two for the
 * segment's four with vec_perm. The multiplies are by constants: shifts and
 * adds. Edges 8 pixels apart start 8-byte aligned; the C one otherwise.
 */

static void (*lf_luma_h_c)(uint8_t *, ptrdiff_t, int, const int32_t *, const uint8_t *, const uint8_t *);
static void (*lf_luma_v_c)(uint8_t *, ptrdiff_t, int, const int32_t *, const uint8_t *, const uint8_t *);

#define LF_CLIP(x, t) vec_min(vec_max(x, vec_sub(vec_splat_s16(0), t)), t)

/* Each segment's line 0, or line 3, in all four of its lanes. */
static av_always_inline vec_s16 lf_line(vec_s16 v, int line)
{
    const vec_u8 l0 = { 0, 1, 0, 1, 0, 1, 0, 1, 8, 9, 8, 9, 8, 9, 8, 9 };
    const vec_u8 l3 = { 6, 7, 6, 7, 6, 7, 6, 7, 14, 15, 14, 15, 14, 15, 14, 15 };
    return vec_perm(v, v, line ? l3 : l0);
}

static av_always_inline vec_s16 lf_abs(vec_s16 v)
{
    return vec_max(v, vec_sub(vec_splat_s16(0), v));
}

/* v[0] to v[7] are p3 to q3; 0 if nothing changed. beta and tc are the 8-bit
 * ones, shifted left by shift for a higher bit depth. */
static av_always_inline int lf_luma(vec_s16 v[8], int beta, const int32_t *tc_in, const uint8_t *no_p,
                                    const uint8_t *no_q, const int shift)
{
    const vec_u16 one = vec_splat_u16(1), two = vec_splat_u16(2), three = vec_splat_u16(3);
    const vec_u8 zero8 = vec_splat_u8(0), all8 = vec_splat_u8(-1);
    const vec_s16 p3 = v[0], p2 = v[1], p1 = v[2], p0 = v[3], q0 = v[4], q1 = v[5], q2 = v[6], q3 = v[7];
    /* Built without going through memory, which a vector load right after the
     * stores would wait for: each segment's in its four lanes. */
    const vec_s16 beta_v = (vec_s16)vec_mergeh(zero8, splat_byte(beta << shift));
    const vec_s16 beta3 = vec_sra(beta_v, three), beta2 = vec_sra(beta_v, two);
    const vec_s16 beta_nd = vec_sra(vec_add(beta_v, vec_sra(beta_v, one)), three);
    const vec_s16 tc = vec_sld((vec_s16)vec_mergeh(zero8, splat_byte(tc_in[0] << shift)),
                               (vec_s16)vec_mergeh(zero8, splat_byte(tc_in[1] << shift)), 8);
    const vector bool short allow_p = (vector bool short)vec_sld(no_p[0] ? zero8 : all8, no_p[1] ? zero8 : all8, 8);
    const vector bool short allow_q = (vector bool short)vec_sld(no_q[0] ? zero8 : all8, no_q[1] ? zero8 : all8, 8);

    {
        const vec_s16 dp = lf_abs(vec_sub(vec_add(p2, p0), vec_sl(p1, one)));
        const vec_s16 dq = lf_abs(vec_sub(vec_add(q2, q0), vec_sl(q1, one)));
        const vec_s16 d = vec_add(dp, dq);
        const vector bool short filt = vec_cmplt(vec_add(lf_line(d, 0), lf_line(d, 3)), beta_v);
        const vec_s16 tc25 = vec_sra(vec_add(vec_add(vec_sl(tc, two), tc), (vec_s16)one), one);
        const vector bool short s = vec_and(vec_and(vec_cmplt(vec_add(lf_abs(vec_sub(p3, p0)), lf_abs(vec_sub(q3, q0))), beta3),
                                               vec_cmplt(lf_abs(vec_sub(p0, q0)), tc25)),
                                       vec_cmplt(vec_sl(d, one), beta2));
        const vector bool short strong = vec_and(filt, vec_and((vector bool short)lf_line((vec_s16)s, 0),
                                                          (vector bool short)lf_line((vec_s16)s, 3)));
        const vector bool short nd_p = vec_cmplt(vec_add(lf_line(dp, 0), lf_line(dp, 3)), beta_nd);
        const vector bool short nd_q = vec_cmplt(vec_add(lf_line(dq, 0), lf_line(dq, 3)), beta_nd);
        vec_s16 sp0, sp1, sp2, sq0, sq1, sq2, delta, wp1, wq1;
        vector bool short weak;
        if (vec_all_eq((vec_s16)filt, vec_splat_s16(0)))
            return 0;

        {
            const vec_s16 tc2 = vec_sl(tc, one), four = vec_splat_s16(4);
            const vec_s16 pq0 = vec_add(p0, q0);
            /* (p2 + 2p1 + 2p0 + 2q0 + q1 + 4) >> 3 and so on, less the pixel, clipped. */
            sp0 = vec_add(p0, LF_CLIP(vec_sub(vec_sra(vec_add(vec_add(vec_add(p2, q1), vec_sl(vec_add(p1, pq0), one)), four), three), p0), tc2));
            sq0 = vec_add(q0, LF_CLIP(vec_sub(vec_sra(vec_add(vec_add(vec_add(q2, p1), vec_sl(vec_add(q1, pq0), one)), four), three), q0), tc2));
            sp1 = vec_add(p1, LF_CLIP(vec_sub(vec_sra(vec_add(vec_add(vec_add(p2, p1), pq0), (vec_s16)two), two), p1), tc2));
            sq1 = vec_add(q1, LF_CLIP(vec_sub(vec_sra(vec_add(vec_add(vec_add(q2, q1), pq0), (vec_s16)two), two), q1), tc2));
            sp2 = vec_add(p2, LF_CLIP(vec_sub(vec_sra(vec_add(vec_add(vec_add(vec_sl(p3, one), vec_add(vec_sl(p2, one), p2)), vec_add(p1, pq0)), four), three), p2), tc2));
            sq2 = vec_add(q2, LF_CLIP(vec_sub(vec_sra(vec_add(vec_add(vec_add(vec_sl(q3, one), vec_add(vec_sl(q2, one), q2)), vec_add(q1, pq0)), four), three), q2), tc2));
        }
        {
            /* (9 (q0 - p0) - 3 (q1 - p1) + 8) >> 4 */
            const vec_s16 a = vec_sub(q0, p0), b = vec_sub(q1, p1), tc_2 = vec_sra(tc, one);
            delta = vec_sra(vec_add(vec_sub(vec_add(vec_sl(a, three), a), vec_add(vec_sl(b, one), b)),
                                    vec_sl((vec_s16)one, three)), vec_splat_u16(4));
            weak = vec_andc(vec_and(filt, vec_cmplt(lf_abs(delta), vec_add(vec_sl(tc, three), vec_sl(tc, one)))), strong);
            delta = LF_CLIP(delta, tc);
            wp1 = vec_add(p1, LF_CLIP(vec_sra(vec_add(vec_sub(vec_sra(vec_add(vec_add(p2, p0), (vec_s16)one), one), p1), delta), one), tc_2));
            wq1 = vec_add(q1, LF_CLIP(vec_sra(vec_sub(vec_sub(vec_sra(vec_add(vec_add(q2, q0), (vec_s16)one), one), q1), delta), one), tc_2));
        }
        {
            const vector bool short sp = vec_and(strong, allow_p), sq = vec_and(strong, allow_q);
            const vector bool short wp = vec_and(weak, allow_p), wq = vec_and(weak, allow_q);
            v[1] = vec_sel(p2, sp2, sp);
            v[2] = vec_sel(vec_sel(p1, sp1, sp), wp1, vec_and(wp, nd_p));
            v[3] = vec_sel(vec_sel(p0, sp0, sp), vec_add(p0, delta), wp);
            v[4] = vec_sel(vec_sel(q0, sq0, sq), vec_sub(q0, delta), wq);
            v[5] = vec_sel(vec_sel(q1, sq1, sq), wq1, vec_and(wq, nd_q));
            v[6] = vec_sel(q2, sq2, sq);
        }
        return 1;
    }
}

static void lf_luma_h_vmx(uint8_t *pix, ptrdiff_t stride, int beta, const int32_t *tc, const uint8_t *no_p,
                          const uint8_t *no_q)
{
    const vec_u8 zero = vec_splat_u8(0);
    vec_s16 v[8];
    if ((((uintptr_t)pix | stride) & 3) || beta > 255 || (unsigned)tc[0] > 255 || (unsigned)tc[1] > 255) {
        lf_luma_h_c(pix, stride, beta, tc, no_p, no_q);
        return;
    }
    for (int i = 0; i < 8; i++)
        v[i] = (vec_s16)vec_mergeh(zero, pel_load(pix + (i - 4) * stride));
    if (!lf_luma(v, beta, tc, no_p, no_q, 0))
        return;
    for (int i = 1; i < 7; i++)
        pel_store(pix + (i - 4) * stride, vec_packsu(v[i], v[i]), 8);
}

/* 8 rows of 8 bytes, each the first 8 of r[i], into 8 columns: c[0] has
 * columns 0 and 1, c[1] 2 and 3, and so on. */
static av_always_inline void lf_transpose(vec_u8 c[4], const vec_u8 r[8])
{
    const vec_u8 a0 = vec_mergeh(r[0], r[4]), a1 = vec_mergeh(r[1], r[5]);
    const vec_u8 a2 = vec_mergeh(r[2], r[6]), a3 = vec_mergeh(r[3], r[7]);
    const vec_u8 b0 = vec_mergeh(a0, a2), b1 = vec_mergel(a0, a2);
    const vec_u8 b2 = vec_mergeh(a1, a3), b3 = vec_mergel(a1, a3);
    c[0] = vec_mergeh(b0, b2);
    c[1] = vec_mergel(b0, b2);
    c[2] = vec_mergeh(b1, b3);
    c[3] = vec_mergel(b1, b3);
}

static void lf_luma_v_vmx(uint8_t *pix, ptrdiff_t stride, int beta, const int32_t *tc, const uint8_t *no_p,
                          const uint8_t *no_q)
{
    const vec_u8 zero = vec_splat_u8(0);
    vec_u8 r[8], c[4];
    vec_s16 v[8];
    if ((((uintptr_t)pix | stride) & 3) || beta > 255 || (unsigned)tc[0] > 255 || (unsigned)tc[1] > 255) {
        lf_luma_v_c(pix, stride, beta, tc, no_p, no_q);
        return;
    }
    for (int i = 0; i < 8; i++)
        r[i] = pel_load(pix - 4 + i * stride);
    lf_transpose(c, r);
    for (int i = 0; i < 4; i++) {
        v[2 * i]     = (vec_s16)vec_mergeh(zero, c[i]);
        v[2 * i + 1] = (vec_s16)vec_mergel(zero, c[i]);
    }
    if (!lf_luma(v, beta, tc, no_p, no_q, 0))
        return;
    for (int i = 0; i < 4; i++) {
        const vec_u8 w = vec_packsu(v[2 * i], v[2 * i + 1]);
        r[2 * i]     = w;
        r[2 * i + 1] = vec_sld(w, w, 8);
    }
    lf_transpose(c, r);
    for (int i = 0; i < 4; i++) {
        pel_store(pix - 4 + 2 * i * stride, c[i], 8);
        pel_store(pix - 4 + (2 * i + 1) * stride, vec_sld(c[i], c[i], 8), 8);
    }
}

static av_cold void hevc_lf_init_vmx128(HEVCDSPContext *c, const int bit_depth)
{
    if (bit_depth != 8 || !PPC_ALTIVEC(av_get_cpu_flags()))
        return;
    lf_luma_h_c = c->hevc_h_loop_filter_luma;
    lf_luma_v_c = c->hevc_v_loop_filter_luma;
    c->hevc_h_loop_filter_luma = lf_luma_h_vmx;
    c->hevc_v_loop_filter_luma = lf_luma_v_vmx;
}

/*
 * 10-bit video (Main 10) in VMX128: the full-pixel predictions, SAO and the
 * luma deblocking, eight 16-bit samples a vector. Samples are within 0 to
 * 1023, so the sums stay within 16 bits as at 8 bits; results are clipped to
 * 1023 with vec_min. Blocks a multiple of 4 pixels wide, rows 4-byte aligned;
 * the C functions otherwise.
 */

static void (*pel10_c)(int16_t *, const uint8_t *, ptrdiff_t, int, intptr_t, intptr_t, int);
static void (*pel10_uni_c)(uint8_t *, ptrdiff_t, const uint8_t *, ptrdiff_t, int, intptr_t, intptr_t, int);
static void (*pel10_uni_w_c)(uint8_t *, ptrdiff_t, const uint8_t *, ptrdiff_t, int, int, int, int,
                             intptr_t, intptr_t, int);
static void (*pel10_bi_c)(uint8_t *, ptrdiff_t, const uint8_t *, ptrdiff_t, const int16_t *, int,
                          intptr_t, intptr_t, int);
static void (*sao10_band_c)(uint8_t *, const uint8_t *, ptrdiff_t, ptrdiff_t, const int16_t *, int, int, int);
static void (*sao10_edge_c)(uint8_t *, const uint8_t *, ptrdiff_t, const int16_t *, int, int, int);
static void (*lf10_luma_h_c)(uint8_t *, ptrdiff_t, int, const int32_t *, const uint8_t *, const uint8_t *);
static void (*lf10_luma_v_c)(uint8_t *, ptrdiff_t, int, const int32_t *, const uint8_t *, const uint8_t *);

/* A row's pieces of 8 pixels, then 4, w a multiple of 4. */
#define PEL10_ROW(w, x, n, ...)                    \
    for (int x = 0; x < (w);) {                    \
        const int n = (w) - x >= 8 ? 8 : 4;        \
        __VA_ARGS__                                \
        x += n;                                    \
    }

static av_always_inline vec_s16 max10(void)
{
    const vec_s16 one = vec_splat_s16(1);
    return vec_sub(vec_sl(one, vec_splat_u16(10)), one);
}

static av_always_inline vec_s16 clip10(vec_s16 v)
{
    return vec_min(vec_max(v, vec_splat_s16(0)), max10());
}

/* n (8 or 4) pixels of v to p, 4-byte aligned. */
static av_always_inline void store10(uint8_t *p, vec_s16 v, int n)
{
    if (n == 8 && !((uintptr_t)p & 15)) {
        vec_st(v, 0, (int16_t *)p);
    } else {
        pel_store(p, (vec_u8)v, 8);
        if (n == 8)
            pel_store(p + 8, vec_sld((vec_u8)v, (vec_u8)v, 8), 8);
    }
}

static void pel10_pixels_vmx(int16_t *dst, const uint8_t *src, ptrdiff_t srcstride, int height,
                             intptr_t mx, intptr_t my, int width)
{
    const vec_u16 four = vec_splat_u16(4);
    if (((uintptr_t)dst & 15) || (width & 3)) {
        pel10_c(dst, src, srcstride, height, mx, my, width);
        return;
    }
    for (int y = 0; y < height; y++) {
        PEL10_ROW(width, x, n, {
            const vec_s16 h = (vec_s16)vec_sl((vec_u16)pel_load(src + 2 * x), four);
            if (n == 8)
                vec_st(h, 0, dst + x);
            else
                pel_store((uint8_t *)(dst + x), (vec_u8)h, 8);
        })
        src += srcstride;
        dst += MAX_PB_SIZE;
    }
}

static void pel10_uni_vmx(uint8_t *dst, ptrdiff_t dststride, const uint8_t *src, ptrdiff_t srcstride,
                          int height, intptr_t mx, intptr_t my, int width)
{
    if (!PEL_OK(dst, dststride, width)) {
        pel10_uni_c(dst, dststride, src, srcstride, height, mx, my, width);
        return;
    }
    for (int y = 0; y < height; y++) {
        PEL10_ROW(width, x, n, {
            store10(dst + 2 * x, (vec_s16)pel_load(src + 2 * x), n);
        })
        src += srcstride;
        dst += dststride;
    }
}

/* (src << 4 + src2 + 16) >> 5, clipped: a sum past 16 bits only clips anyway. */
static void pel10_bi_vmx(uint8_t *dst, ptrdiff_t dststride, const uint8_t *src, ptrdiff_t srcstride,
                         const int16_t *src2, int height, intptr_t mx, intptr_t my, int width)
{
    const vec_u16 four = vec_splat_u16(4), five = vec_splat_u16(5);
    const vec_s16 round = vec_sl(vec_splat_s16(1), four);
    if (!PEL_OK(dst, dststride, width) || ((uintptr_t)src2 & 15)) {
        pel10_bi_c(dst, dststride, src, srcstride, src2, height, mx, my, width);
        return;
    }
    for (int y = 0; y < height; y++) {
        PEL10_ROW(width, x, n, {
            const vec_s16 a = (vec_s16)vec_sl((vec_u16)pel_load(src + 2 * x), four);
            const vec_s16 b = n == 8 ? vec_ld(0, src2 + x) :
                              vec_perm(vec_ld(0, src2 + x), vec_ld(7, src2 + x), vec_lvsl(0, src2 + x));
            store10(dst + 2 * x, clip10(vec_sra(vec_adds(vec_adds(a, b), round), five)), n);
        })
        src  += srcstride;
        dst  += dststride;
        src2 += MAX_PB_SIZE;
    }
}

/* ((src << 4) * wx + (1 << (shift - 1))) >> shift, shift being denom + 4,
 * plus ox << 2, clipped, in floats: src * wx / 2^denom + (ox << 2) + 0.5,
 * truncated, which floors all but what clips to 0. The product is 17 bits at
 * most, exact in a float. */
static void pel10_uni_w_vmx(uint8_t *dst, ptrdiff_t dststride, const uint8_t *src, ptrdiff_t srcstride,
                            int height, int denom, int wx, int ox, intptr_t mx, intptr_t my, int width)
{
    DECLARE_ALIGNED(16, float, k)[4];
    vec_f scale, offset;
    if (!PEL_OK(dst, dststride, width)) {
        pel10_uni_w_c(dst, dststride, src, srcstride, height, denom, wx, ox, mx, my, width);
        return;
    }
    k[0] = (float)wx / (1 << denom);
    k[1] = ox * 4 + 0.5f;
    {
        const vec_f v = vec_ld(0, k);
        scale  = (vec_f)SPLAT_WORD(v, 0);
        offset = (vec_f)SPLAT_WORD(v, 1);
    }
    for (int y = 0; y < height; y++) {
        PEL10_ROW(width, x, n, {
            const vec_u16 h = (vec_u16)pel_load(src + 2 * x);
            store10(dst + 2 * x, clip10(vec_packs(pel_w(h, 0, scale, offset), pel_w(h, 1, scale, offset))), n);
        })
        src += srcstride;
        dst += dststride;
    }
}

/* Each lane's halfword of the table t (index i, 0 to 7) by vec_perm: the bytes 2i and 2i + 1. */
static av_always_inline vec_u8 lane_index(vec_u16 i)
{
    return (vec_u8)vec_add(vec_add(vec_sl(i, vec_splat_u16(9)), vec_sl(i, vec_splat_u16(1))),
                           vec_splat_u16(1));
}

static void sao10_band_vmx(uint8_t *dst, const uint8_t *src, ptrdiff_t stride_dst, ptrdiff_t stride_src,
                           const int16_t *sao_offset_val, int sao_left_class, int width, int height)
{
    DECLARE_ALIGNED(16, int16_t, table)[32] = { 0 };
    const vec_u16 five = vec_splat_u16(5), fifteen = vec_splat_u16(15);
    vec_s16 t0, t1, t2, t3;
    if (((uintptr_t)dst | stride_dst) & 7) {
        sao10_band_c(dst, src, stride_dst, stride_src, sao_offset_val, sao_left_class, width, height);
        return;
    }
    for (int k = 0; k < 4; k++)
        table[(k + sao_left_class) & 31] = sao_offset_val[k + 1];
    t0 = vec_ld(0, table);
    t1 = vec_ld(16, table);
    t2 = vec_ld(32, table);
    t3 = vec_ld(48, table);
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x += 8) {
            const vec_s16 v = (vec_s16)pel_load(src + 2 * x);
            const vec_u16 band = vec_sr((vec_u16)v, five);
            const vec_u8 i = lane_index(vec_and(band, fifteen));
            const vec_s16 off = vec_sel(vec_perm(t0, t1, i), vec_perm(t2, t3, i), vec_cmpgt(band, fifteen));
            store10(dst + 2 * x, clip10(vec_add(v, off)), width - x > 4 ? 8 : 4);
        }
        dst += stride_dst;
        src += stride_src;
    }
}

static void sao10_edge_vmx(uint8_t *dst, const uint8_t *src, ptrdiff_t stride_dst, const int16_t *sao_offset_val,
                           int eo, int width, int height)
{
    static const int8_t pos[4][2][2] = {
        { { -1,  0 }, {  1, 0 } },
        { {  0, -1 }, {  0, 1 } },
        { { -1, -1 }, {  1, 1 } },
        { {  1, -1 }, { -1, 1 } },
    };
    const ptrdiff_t stride_src = 2 * MAX_PB_SIZE + AV_INPUT_BUFFER_PADDING_SIZE; /* bytes */
    const ptrdiff_t a = 2 * pos[eo][0][0] + pos[eo][0][1] * stride_src;
    const ptrdiff_t b = 2 * pos[eo][1][0] + pos[eo][1][1] * stride_src;
    DECLARE_ALIGNED(16, int16_t, table)[8] = { 0 };
    const vec_s16 two = vec_splat_s16(2);
    vec_s16 t;
    if ((((uintptr_t)dst | stride_dst) & 7) || ((uintptr_t)src & 15)) {
        sao10_edge_c(dst, src, stride_dst, sao_offset_val, eo, width, height);
        return;
    }
    /* By 2 plus the two signs: edge_idx's order. */
    table[0] = sao_offset_val[1];
    table[1] = sao_offset_val[2];
    table[2] = sao_offset_val[0];
    table[3] = sao_offset_val[3];
    table[4] = sao_offset_val[4];
    t = vec_ld(0, table);
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x += 8) {
            const vec_s16 c = vec_ld(2 * x, (const int16_t *)src);
            const vec_s16 pa = (vec_s16)pel_load(src + 2 * x + a), pb = (vec_s16)pel_load(src + 2 * x + b);
            const vec_s16 sa = vec_sub((vec_s16)vec_cmpgt(pa, c), (vec_s16)vec_cmpgt(c, pa));
            const vec_s16 sb = vec_sub((vec_s16)vec_cmpgt(pb, c), (vec_s16)vec_cmpgt(c, pb));
            const vec_u8 i = lane_index((vec_u16)vec_add(vec_add(sa, sb), two));
            store10(dst + 2 * x, clip10(vec_add(c, vec_perm(t, t, i))), width - x > 4 ? 8 : 4);
        }
        src += stride_src;
        dst += stride_dst;
    }
}

/* 8 rows of 8 halfwords into 8 columns; the same undoes it. */
static av_always_inline void lf10_transpose(vec_s16 c[8], const vec_s16 r[8])
{
    const vec_s16 a0 = vec_mergeh(r[0], r[4]), a1 = vec_mergel(r[0], r[4]);
    const vec_s16 a2 = vec_mergeh(r[1], r[5]), a3 = vec_mergel(r[1], r[5]);
    const vec_s16 a4 = vec_mergeh(r[2], r[6]), a5 = vec_mergel(r[2], r[6]);
    const vec_s16 a6 = vec_mergeh(r[3], r[7]), a7 = vec_mergel(r[3], r[7]);
    const vec_s16 b0 = vec_mergeh(a0, a4), b1 = vec_mergel(a0, a4);
    const vec_s16 b2 = vec_mergeh(a1, a5), b3 = vec_mergel(a1, a5);
    const vec_s16 b4 = vec_mergeh(a2, a6), b5 = vec_mergel(a2, a6);
    const vec_s16 b6 = vec_mergeh(a3, a7), b7 = vec_mergel(a3, a7);
    c[0] = vec_mergeh(b0, b4);
    c[1] = vec_mergel(b0, b4);
    c[2] = vec_mergeh(b1, b5);
    c[3] = vec_mergel(b1, b5);
    c[4] = vec_mergeh(b2, b6);
    c[5] = vec_mergel(b2, b6);
    c[6] = vec_mergeh(b3, b7);
    c[7] = vec_mergel(b3, b7);
}

/* beta and tc as at 10 bits (4 times the 8-bit ones) fit splat_byte up to 255. */
#define LF10_OK(pix, stride, beta, tc) \
    (!(((uintptr_t)(pix) | (stride)) & 3) && (beta) < 64 && (unsigned)(tc)[0] < 64 && (unsigned)(tc)[1] < 64)

static void lf10_luma_h_vmx(uint8_t *pix, ptrdiff_t stride, int beta, const int32_t *tc, const uint8_t *no_p,
                            const uint8_t *no_q)
{
    vec_s16 v[8];
    if (!LF10_OK(pix, stride, beta, tc)) {
        lf10_luma_h_c(pix, stride, beta, tc, no_p, no_q);
        return;
    }
    for (int i = 0; i < 8; i++)
        v[i] = (vec_s16)pel_load(pix + (i - 4) * stride);
    if (!lf_luma(v, beta, tc, no_p, no_q, 2))
        return;
    for (int i = 1; i < 7; i++)
        store10(pix + (i - 4) * stride, clip10(v[i]), 8);
}

static void lf10_luma_v_vmx(uint8_t *pix, ptrdiff_t stride, int beta, const int32_t *tc, const uint8_t *no_p,
                            const uint8_t *no_q)
{
    vec_s16 r[8], v[8];
    if (!LF10_OK(pix, stride, beta, tc)) {
        lf10_luma_v_c(pix, stride, beta, tc, no_p, no_q);
        return;
    }
    for (int i = 0; i < 8; i++)
        r[i] = (vec_s16)pel_load(pix - 8 + i * stride);
    lf10_transpose(v, r);
    if (!lf_luma(v, beta, tc, no_p, no_q, 2))
        return;
    for (int i = 0; i < 8; i++)
        v[i] = clip10(v[i]);
    lf10_transpose(r, v);
    for (int i = 0; i < 8; i++)
        store10(pix - 8 + i * stride, r[i], 8);
}

static av_cold void hevc_10_init_vmx128(HEVCDSPContext *c, const int bit_depth)
{
    if (bit_depth != 10 || !PPC_ALTIVEC(av_get_cpu_flags()))
        return;
    pel10_c       = c->put_hevc_qpel[0][0][0];
    pel10_uni_c   = c->put_hevc_qpel_uni[0][0][0];
    pel10_uni_w_c = c->put_hevc_qpel_uni_w[0][0][0];
    pel10_bi_c    = c->put_hevc_qpel_bi[0][0][0];
    for (int i = 0; i < 10; i++) {
        c->put_hevc_qpel[i][0][0] = c->put_hevc_epel[i][0][0] = pel10_pixels_vmx;
        c->put_hevc_qpel_uni[i][0][0] = c->put_hevc_epel_uni[i][0][0] = pel10_uni_vmx;
        c->put_hevc_qpel_uni_w[i][0][0] = c->put_hevc_epel_uni_w[i][0][0] = pel10_uni_w_vmx;
        c->put_hevc_qpel_bi[i][0][0] = c->put_hevc_epel_bi[i][0][0] = pel10_bi_vmx;
    }
    sao10_band_c = c->sao_band_filter[0];
    sao10_edge_c = c->sao_edge_filter[0];
    for (int i = 0; i < 5; i++) {
        c->sao_band_filter[i] = sao10_band_vmx;
        c->sao_edge_filter[i] = sao10_edge_vmx;
    }
    lf10_luma_h_c = c->hevc_h_loop_filter_luma;
    lf10_luma_v_c = c->hevc_v_loop_filter_luma;
    c->hevc_h_loop_filter_luma = lf10_luma_h_vmx;
    c->hevc_v_loop_filter_luma = lf10_luma_v_vmx;
}

/*
 * The inverse transforms of 8x8, 16x16 and 32x32 blocks, and the adding of a
 * residual to the picture, in VMX128.  The C transform multiplies each
 * coefficient by a table entry: a load and an 11-cycle mullw apiece, most of
 * the 10-bit decode's time at 1080p.  VMX128 has no integer vector multiply,
 * but each pass's sums are of integers, and a float holds every integer up to
 * 2^24 exactly: with the transform split once into its even and odd rows, as
 * the C one is, a sum has at most H/2 products of a coefficient by at most 90,
 * so while no input exceeds IDCT_BOUND(H) every product and partial sum is
 * exact and the float sums are the C sums.  They are turned to integers, added
 * and subtracted, rounded, shifted and saturated to 16 bits there, as the C
 * code does.  A block with a larger input in either pass goes to the C
 * transform, which the first pass leaves untouched for it by writing elsewhere.
 * Only the rows and columns the C transform reads are read (col_limit); the
 * rest are zero.
 */
#define IDCT_BOUND(H) ((1 << 24) / (45 * (H)))

/* The magnitudes of the 32-point transform's entries, by the angle j(2y+1),
 * modulo 128 and folded to 0..32, of the cosine each approximates. */
static const uint8_t idct_magnitude[33] = {
    64, 90, 90, 90, 89, 88, 87, 85, 83, 82, 80, 78, 75, 73, 70, 67,
    64, 61, 57, 54, 50, 46, 43, 38, 36, 31, 25, 22, 18, 13,  9,  4, 0,
};

/* idct_splat[j][y]: the entry for row j and column y (y < 16) in each lane;
 * idct_row[k]: row k's first 16 entries. */
DECLARE_ALIGNED(16, static float, idct_splat)[32][16][4];
DECLARE_ALIGNED(16, static float, idct_row)[32][16];
static void (*idct_c[2][4])(int16_t *coeffs, int col_limit); /* [8 bits, 10 bits][log2 size - 2] */
static void (*add_residual_c[2][4])(uint8_t *dst, const int16_t *res, ptrdiff_t stride);

static int idct_entry(int j, int y)
{
    int n = (j * (2 * y + 1)) & 127, m = n & 63;
    if (!j)
        return 64;
    if (m > 32)
        m = 64 - m;
    return n > 32 && n < 96 ? -idct_magnitude[m] : idct_magnitude[m];
}

static av_cold void idct_tables_init(void)
{
    for (int j = 0; j < 32; j++)
        for (int y = 0; y < 16; y++) {
            const float t = idct_entry(j, y);
            idct_row[j][y] = t;
            for (int l = 0; l < 4; l++)
                idct_splat[j][y][l] = t;
        }
}

/* The largest magnitude among rows rows of 8-sample groups groups wide. */
static av_always_inline int idct_max(const int16_t *src, int H, int rows, int groups)
{
    vec_s16 m = vec_splat_s16(0);
    for (int j = 0; j < rows; j++)
        for (int g = 0; g < groups; g++)
            m = vec_max(m, vec_abss(vec_ld(0, src + j * H + g * 8)));
    m = vec_max(m, vec_sld(m, m, 8));
    m = vec_max(m, vec_sld(m, m, 4));
    m = vec_max(m, vec_sld(m, m, 2));
    DECLARE_ALIGNED(16, int16_t, out)[8];
    vec_st(m, 0, out);
    return out[0];
}

/* (v + add) >> shift, saturated to 16 bits, for two vectors of 32-bit sums. */
static av_always_inline vec_s16 idct_scale(vec_s32 hi, vec_s32 lo, vec_s32 add, vec_u32 shift)
{
    return vec_packs(vec_sra(vec_add(hi, add), shift), vec_sra(vec_add(lo, add), shift));
}

/* The columns: dst[y][i] from src[j][i] for j < rows, i in groups of 8. */
static av_always_inline void idct_columns(int16_t *dst, const int16_t *src, int H, int rows, int groups)
{
    const int scale = 32 / H;
    const vec_s32 add = vec_sl(vec_splat_s32(1), vec_splat_u32(6));
    const vec_u32 shift = vec_splat_u32(7);
    vec_f x[32][2];
    for (int g = 0; g < groups; g++) {
        for (int j = 0; j < rows; j++) {
            const vec_s16 v = vec_ld(0, src + j * H + g * 8);
            x[j][0] = vec_ctf(vec_unpackh(v), 0);
            x[j][1] = vec_ctf(vec_unpackl(v), 0);
        }
        for (int y = 0; y < H / 2; y++) {
            vec_f e0 = (vec_f)vec_splat_u32(0), e1 = e0, o0 = e0, o1 = e0;
            for (int j = 0; j < rows; j += 2) {
                const vec_f c = vec_ld(0, idct_splat[j * scale][y]);
                e0 = vec_madd(c, x[j][0], e0);
                e1 = vec_madd(c, x[j][1], e1);
            }
            for (int j = 1; j < rows; j += 2) {
                const vec_f c = vec_ld(0, idct_splat[j * scale][y]);
                o0 = vec_madd(c, x[j][0], o0);
                o1 = vec_madd(c, x[j][1], o1);
            }
            const vec_s32 ie0 = vec_cts(e0, 0), ie1 = vec_cts(e1, 0);
            const vec_s32 io0 = vec_cts(o0, 0), io1 = vec_cts(o1, 0);
            vec_st(idct_scale(vec_add(ie0, io0), vec_add(ie1, io1), add, shift), 0, dst + y * H + g * 8);
            vec_st(idct_scale(vec_sub(ie0, io0), vec_sub(ie1, io1), add, shift), 0,
                   dst + (H - 1 - y) * H + g * 8);
        }
    }
}

/* The rows: dst[y][x] from src[y][k] for k < cols (a multiple of 4, at most H). */
static av_always_inline void idct_rows(int16_t *dst, const int16_t *src, int H, int cols, int bit_depth)
{
    const int scale = 32 / H, n = H / 8; /* n vectors of 4 sums each for the first H/2 outputs */
    const vec_u32 shift = (vec_u32){ 20 - bit_depth, 20 - bit_depth, 20 - bit_depth, 20 - bit_depth };
    const vec_s32 add = vec_sl(vec_splat_s32(1), (vec_u32){ 19 - bit_depth, 19 - bit_depth, 19 - bit_depth,
                                                            19 - bit_depth });
    const vec_u8 reverse = { 12, 13, 14, 15, 8, 9, 10, 11, 4, 5, 6, 7, 0, 1, 2, 3 };
    for (int y = 0; y < H; y++) {
        vec_f e[4], o[4];
        for (int v = 0; v < n; v++)
            e[v] = o[v] = (vec_f)vec_splat_u32(0);
        for (int k = 0; k < cols; k += 8) {
            const vec_s16 s = vec_ld(0, src + y * H + k);
            const vec_f a[2] = { vec_ctf(vec_unpackh(s), 0), vec_ctf(vec_unpackl(s), 0) };
            for (int h = 0; h < 2 && k + 4 * h < cols; h++) {
                const int kk = k + 4 * h;
                const vec_f a0 = vec_splat(a[h], 0), a1 = vec_splat(a[h], 1);
                const vec_f a2 = vec_splat(a[h], 2), a3 = vec_splat(a[h], 3);
                for (int v = 0; v < n; v++) {
                    e[v] = vec_madd(a0, vec_ld(0, &idct_row[kk * scale][4 * v]), e[v]);
                    o[v] = vec_madd(a1, vec_ld(0, &idct_row[(kk + 1) * scale][4 * v]), o[v]);
                    e[v] = vec_madd(a2, vec_ld(0, &idct_row[(kk + 2) * scale][4 * v]), e[v]);
                    o[v] = vec_madd(a3, vec_ld(0, &idct_row[(kk + 3) * scale][4 * v]), o[v]);
                }
            }
        }
        /* The first half in order, the second the differences reversed. */
        vec_s32 out[8];
        for (int v = 0; v < n; v++) {
            const vec_s32 ie = vec_cts(e[v], 0), io = vec_cts(o[v], 0);
            out[v] = vec_add(ie, io);
            out[2 * n - 1 - v] = vec_perm(vec_sub(ie, io), vec_sub(ie, io), reverse);
        }
        for (int v = 0; v < n; v++)
            vec_st(idct_scale(out[2 * v], out[2 * v + 1], add, shift), 0, dst + y * H + 8 * v);
    }
}

static av_always_inline void idct_vmx(int16_t *coeffs, int col_limit, int log2, int bit_depth)
{
    const int H = 1 << log2;
    /* The C transform's reach: rows below limit2 in its column pass, columns below limit in its row pass. */
    const int limit = FFMIN(col_limit, H), limit2 = FFMIN(col_limit + 4, H);
    const int groups = (limit + 7) >> 3, cols = (limit + 3) & ~3;
    DECLARE_ALIGNED(16, int16_t, tmp)[32 * 32];
    if (((uintptr_t)coeffs & 15) || idct_max(coeffs, H, limit2, groups) > IDCT_BOUND(H)) {
        idct_c[bit_depth > 8][log2 - 2](coeffs, col_limit);
        return;
    }
    idct_columns(tmp, coeffs, H, limit2, groups);
    if (idct_max(tmp, H, H, groups) > IDCT_BOUND(H)) {
        idct_c[bit_depth > 8][log2 - 2](coeffs, col_limit);
        return;
    }
    idct_rows(coeffs, tmp, H, cols, bit_depth);
}

#define IDCT_VMX(log2, bd)                                                      \
static void idct_##log2##_##bd##_vmx(int16_t *coeffs, int col_limit)            \
{                                                                               \
    idct_vmx(coeffs, col_limit, log2, bd);                                      \
}
IDCT_VMX(3, 8)
IDCT_VMX(4, 8)
IDCT_VMX(5, 8)
IDCT_VMX(3, 10)
IDCT_VMX(4, 10)
IDCT_VMX(5, 10)

/* The residual added to the picture and clipped, 16 samples a vector at 8 bits and 8 at 10, where the picture's
 * rows are 16-byte aligned (else the C function). */
static av_always_inline void add_residual_vmx(uint8_t *dst, const int16_t *res, ptrdiff_t stride, int log2,
                                              int bit_depth)
{
    const int H = 1 << log2;
    if (((uintptr_t)dst | (uintptr_t)stride | (uintptr_t)res) & 15) {
        add_residual_c[bit_depth > 8][log2 - 2](dst, res, stride);
        return;
    }
    if (bit_depth == 8) {
        for (int y = 0; y < H; y++, dst += stride, res += H)
            for (int x = 0; x < H; x += 16) {
                const vec_u8 d = vec_ld(x, dst);
                const vec_s16 hi = vec_adds((vec_s16)vec_mergeh(vec_splat_u8(0), d), vec_ld(0, res + x));
                const vec_s16 lo = vec_adds((vec_s16)vec_mergel(vec_splat_u8(0), d), vec_ld(16, res + x));
                vec_st(vec_packsu(hi, lo), x, dst);
            }
    } else {
        const int16_t top = (1 << bit_depth) - 1;
        const vec_s16 max = (vec_s16){ top, top, top, top, top, top, top, top };
        for (int y = 0; y < H; y++, dst += stride, res += H)
            for (int x = 0; x < H; x += 8) {
                const vec_s16 s = vec_adds(vec_ld(2 * x, (const int16_t *)dst), vec_ld(0, res + x));
                vec_st(vec_min(vec_max(s, vec_splat_s16(0)), max), 2 * x, (int16_t *)dst);
            }
    }
}

#define ADD_RESIDUAL_VMX(log2, bd)                                                          \
static void add_residual_##log2##_##bd##_vmx(uint8_t *dst, const int16_t *res, ptrdiff_t stride) \
{                                                                                           \
    add_residual_vmx(dst, res, stride, log2, bd);                                           \
}
ADD_RESIDUAL_VMX(4, 8)
ADD_RESIDUAL_VMX(5, 8)
ADD_RESIDUAL_VMX(3, 10)
ADD_RESIDUAL_VMX(4, 10)
ADD_RESIDUAL_VMX(5, 10)

static av_cold void hevc_idct_init_vmx128(HEVCDSPContext *c, const int bit_depth)
{
    static AVOnce once = AV_ONCE_INIT;
    const int d = bit_depth > 8;
    if ((bit_depth != 8 && bit_depth != 10) || !PPC_ALTIVEC(av_get_cpu_flags()))
        return;
    ff_thread_once(&once, idct_tables_init);
    for (int i = 0; i < 4; i++) {
        idct_c[d][i] = c->idct[i];
        add_residual_c[d][i] = c->add_residual[i];
    }
    if (bit_depth == 8) {
        c->idct[1] = idct_3_8_vmx;
        c->idct[2] = idct_4_8_vmx;
        c->idct[3] = idct_5_8_vmx;
        c->add_residual[2] = add_residual_4_8_vmx;
        c->add_residual[3] = add_residual_5_8_vmx;
    } else {
        c->idct[1] = idct_3_10_vmx;
        c->idct[2] = idct_4_10_vmx;
        c->idct[3] = idct_5_10_vmx;
        c->add_residual[1] = add_residual_3_10_vmx;
        c->add_residual[2] = add_residual_4_10_vmx;
        c->add_residual[3] = add_residual_5_10_vmx;
    }
}

#endif /* HAVE_ALTIVEC */
#endif /* HAVE_VMX128 */

av_cold void ff_hevc_dsp_init_ppc(HEVCDSPContext *c, const int bit_depth)
{
#if HAVE_ALTIVEC && !HAVE_VMX128
    if (!PPC_ALTIVEC(av_get_cpu_flags()))
        return;

    if (bit_depth == 8)
        c->idct[0] = ff_hevc_idct_4x4_8_altivec;
    if (bit_depth == 10)
        c->idct[0] = ff_hevc_idct_4x4_10_altivec;
#endif /* HAVE_ALTIVEC && !HAVE_VMX128 */
#if HAVE_VMX128
    hevc_dsp_init_xenon(c, bit_depth);
#if HAVE_ALTIVEC
    hevc_dsp_init_vmx128(c, bit_depth);
    hevc_idct_init_vmx128(c, bit_depth);
    hevc_pel_init_vmx128(c, bit_depth);
    hevc_sao_init_vmx128(c, bit_depth);
    hevc_lf_init_vmx128(c, bit_depth);
    hevc_10_init_vmx128(c, bit_depth);
#endif
#endif
}
