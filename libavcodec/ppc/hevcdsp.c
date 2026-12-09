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
                                     const int16_t *src2)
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
    default: /* MC_TO_BI */
        r = vec_sra(vec_adds(vec_adds(v, vec_ld(0, src2)), vec_sl(one, vec_splat_u16(6))),
                    vec_splat_u16(7));
        break;
    }
    vmx_store8(dst, vec_packsu(r, r));
}

#define VMX_PARAMS uint8_t *dst, ptrdiff_t dststride, int16_t *dst16, const uint8_t *src, \
                   const int16_t *tmp, ptrdiff_t srcstride, const int16_t *src2,          \
                   int height, int width
#define VMX_ARGS dst, dststride, dst16, src, tmp, srcstride, src2, height, width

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
                vmx_out(to, r, d, d16, s2);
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
                    vmx_out(to, vmx_qpel_h(ph, r0, r1, r2, r3, r4, r5, r6, n), d, d16, s2);
                    r0 = r1; r1 = r2; r2 = r3; r3 = r4; r4 = r5; r5 = r6; r6 = n;
                } else {
                    vmx_out(to, vmx_epel_h(ph, r0, r1, r2, n), d, d16, s2);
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
                    vmx_out(to, vmx_from_tmp(1, ph, r0, r1, r2, r3, r4, r5, r6, n), d, d16, s2);
                    r0 = r1; r1 = r2; r2 = r3; r3 = r4; r4 = r5; r5 = r6; r6 = n;
                } else {
                    vmx_out(to, vmx_from_tmp(0, ph, r0, r1, r2, n, n, n, n, n), d, d16, s2);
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
                 NULL, srcstride, NULL, height + extra, width);
        vmx_pass(luma, my, MC_FROM_TMP, to, dst, dststride, dst16, NULL,
                 tmp_array + before * MAX_PB_SIZE, 0, src2, height, width);
    }
}

/* The stores of eight bytes need 4-byte alignment, which blocks 8 or more
 * wide have, but fall back to the C above if not. */
#define VMX_ALIGNED(dst, dststride) !(((uintptr_t)(dst) | (dststride)) & 3)

#define VMX_FUNCS(pel, luma, dir, d)                                                        \
static void put_hevc_##pel##_##d##_8_vmx(int16_t *dst, const uint8_t *src,                  \
                                         ptrdiff_t srcstride, int height,                   \
                                         intptr_t mx, intptr_t my, int width)               \
{                                                                                           \
    vmx_mc(luma, dir, mx, my, MC_TO_PUT, NULL, 0, dst, src, NULL, srcstride, NULL,          \
           height, width);                                                                  \
}                                                                                           \
static void put_hevc_##pel##_uni_##d##_8_vmx(uint8_t *dst, ptrdiff_t dststride,             \
                                             const uint8_t *src, ptrdiff_t srcstride,       \
                                             int height, intptr_t mx, intptr_t my,          \
                                             int width)                                     \
{                                                                                           \
    if (VMX_ALIGNED(dst, dststride))                                                        \
        vmx_mc(luma, dir, mx, my, MC_TO_UNI, dst, dststride, NULL, src, NULL, srcstride,    \
               NULL, height, width);                                                        \
    else                                                                                    \
        put_hevc_##pel##_uni_##d##_8_xenon(dst, dststride, src, srcstride, height,          \
                                           mx, my, width);                                  \
}                                                                                           \
static void put_hevc_##pel##_bi_##d##_8_vmx(uint8_t *dst, ptrdiff_t dststride,              \
                                            const uint8_t *src, ptrdiff_t srcstride,        \
                                            const int16_t *src2, int height,                \
                                            intptr_t mx, intptr_t my, int width)            \
{                                                                                           \
    if (VMX_ALIGNED(dst, dststride))                                                        \
        vmx_mc(luma, dir, mx, my, MC_TO_BI, dst, dststride, NULL, src, NULL, srcstride,     \
               src2, height, width);                                                        \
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
#endif
#endif
}
