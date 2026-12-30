/*
 * The 8x8 inverse DCTs of MPEG-1, 2 and 4, Motion JPEG and WMV 7 and 8 for
 * Xenon's VMX128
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

/**
 * @file
 * The same results as the C code (simple_idct, wmv2dsp, xvididct), to the bit.
 *
 * VMX128 multiplies only floats, whose 24 bits don't hold a coefficient times a
 * 15-bit weight. So each weight is split into a multiple of 256 and a rest of
 * -128 to 127, and the sums of both products are kept apart until they are
 * integers: four products of any 16-bit number with a weight's upper part, or
 * with its rest, add up to 24 bits at most, so nothing is ever rounded. (Xvid's
 * larger weights can pass 31 bits in all with coefficients over 26000, which only
 * a damaged stream has: those saturate where C wraps.)
 *
 * Both passes work on eight columns at a time, between two transpositions. Most
 * blocks have coefficients in the upper left quarter only, and for those half of
 * the sums and half of the first pass are left out.
 */

#include "config.h"
#include "config_components.h"

#include <string.h>

#include "libavutil/attributes.h"
#include "libavutil/mem_internal.h"
#include "libavcodec/avcodec.h"
#include "libavcodec/idctdsp.h"
#include "libavcodec/simple_idct.h"
#include "libavcodec/wmv2dsp.h"
#include "libavcodec/xvididct.h"

#include "idctdsp_vmx128.h"
#include "vmx128.h"

#if HAVE_VMX128

typedef vector float vec_float;

/* A weight's two parts. */
#define UPPER(w) (((w) + 128) & ~255)
#define REST(w)  ((w) - UPPER(w))
#define WEIGHTS(a, b, c, d) { { UPPER(a), UPPER(b), UPPER(c), UPPER(d) },     \
                              { REST(a),  REST(b),  REST(c),  REST(d)  } }

#define SPLAT_FLOAT(v, n) ((vec_float)SPLAT_WORD(v, n))

/* a * x + b * y, for x and y from vec_ctf(): exact */
typedef struct Sum {
    vec_float upper, rest;
} Sum;

static av_always_inline vec_s32 sum_int(Sum s)
{
    return vec_add(vec_cts(s.upper, 0), vec_cts(s.rest, 0));
}

static av_always_inline Sum mul(vec_float x, vec_float upper, vec_float rest)
{
    const vec_float zero = (vec_float)vec_splat_u32(0);
    return (Sum) { vec_madd(x, upper, zero), vec_madd(x, rest, zero) };
}

static av_always_inline Sum mul_add(Sum s, vec_float x, vec_float upper, vec_float rest)
{
    return (Sum) { vec_madd(x, upper, s.upper), vec_madd(x, rest, s.rest) };
}

static av_always_inline Sum mul_sub(Sum s, vec_float x, vec_float upper, vec_float rest)
{
    return (Sum) { vec_nmsub(x, upper, s.upper), vec_nmsub(x, rest, s.rest) };
}

static av_always_inline void transpose(vec_s16 v[8])
{
    const vec_s16 a0 = vec_mergeh(v[0], v[4]), a1 = vec_mergel(v[0], v[4]);
    const vec_s16 a2 = vec_mergeh(v[1], v[5]), a3 = vec_mergel(v[1], v[5]);
    const vec_s16 a4 = vec_mergeh(v[2], v[6]), a5 = vec_mergel(v[2], v[6]);
    const vec_s16 a6 = vec_mergeh(v[3], v[7]), a7 = vec_mergel(v[3], v[7]);
    const vec_s16 b0 = vec_mergeh(a0, a4), b1 = vec_mergel(a0, a4);
    const vec_s16 b2 = vec_mergeh(a1, a5), b3 = vec_mergel(a1, a5);
    const vec_s16 b4 = vec_mergeh(a2, a6), b5 = vec_mergel(a2, a6);
    const vec_s16 b6 = vec_mergeh(a3, a7), b7 = vec_mergel(a3, a7);

    v[0] = vec_mergeh(b0, b4);
    v[1] = vec_mergel(b0, b4);
    v[2] = vec_mergeh(b1, b5);
    v[3] = vec_mergel(b1, b5);
    v[4] = vec_mergeh(b2, b6);
    v[5] = vec_mergel(b2, b6);
    v[6] = vec_mergeh(b3, b7);
    v[7] = vec_mergel(b3, b7);
}

static av_always_inline vec_s32 half(vec_s16 v, int low)
{
    return low ? vec_unpackl(v) : vec_unpackh(v);
}

static av_always_inline vec_float half_float(vec_s16 v, int low)
{
    return vec_ctf(half(v, low), 0);
}

/* What a block has: nothing outside its upper left quarter, or more. */
static av_always_inline int is_quarter(const vec_s16 v[8])
{
    static const DECLARE_ALIGNED(16, uint16_t, right)[8] = { 0, 0, 0, 0, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF };
    const vec_s16 upper = vec_or(vec_or(v[0], v[1]), vec_or(v[2], v[3]));
    const vec_s16 lower = vec_or(vec_or(v[4], v[5]), vec_or(v[6], v[7]));
    const vec_s16 rest  = vec_or(vec_and(upper, (vec_s16)vec_ld(0, right)), lower);

    return vec_all_eq(rest, vec_splat_s16(0));
}

static av_always_inline void load_block(vec_s16 v[8], const int16_t *block)
{
    for (int i = 0; i < 8; i++)
        v[i] = vec_ld(i * 16, block);
}

static av_always_inline void store_block(int16_t *block, const vec_s16 v[8])
{
    for (int i = 0; i < 8; i++)
        vec_st(v[i], i * 16, block);
}

static av_always_inline void put(uint8_t *dest, ptrdiff_t line_size, const vec_s16 v[8])
{
    for (int i = 0; i < 8; i++)
        store(dest + i * line_size, vec_packsu(v[i], v[i]), 8);
}

static av_always_inline void add(uint8_t *dest, ptrdiff_t line_size, const vec_s16 v[8])
{
    const vec_u8 zero = vec_splat_u8(0);
    const vec_u8 even = widener(dest), odd = widener(dest + line_size);

    for (int i = 0; i < 8; i++) {
        uint8_t *const p = dest + i * line_size;
        const vec_s16 pixels = (vec_s16)vec_perm(vec_ld(0, p), zero, i & 1 ? odd : even);
        const vec_s16 sum = vec_adds(pixels, v[i]);
        store(p, vec_packsu(sum, sum), 8);
    }
}

/* store() writes words, two at a time. */
#define IS_ALIGNED(dest, line_size) (!(((uintptr_t)(dest) | (line_size)) & 7))

/**********************************************************************/
/* simple_idct, 8 bits */

#define W1 22725
#define W2 21407
#define W3 19266
#define W4 16383
#define W5 12873
#define W6 8867
#define W7 4520

static const DECLARE_ALIGNED(16, float, simple_odd)[2][4]  = WEIGHTS(W1, W3, W5, W7);
static const DECLARE_ALIGNED(16, float, simple_even)[2][4] = WEIGHTS(W2, W6, 0, 0);

/* Four columns of a pass. few: v[4] to v[7] are 0. A row with nothing but its
 * first coefficient takes that times 8, which is what comes out with 16384 for
 * W4: whole is what is left of the first two times (16384 - W4) then. */
static av_always_inline void simple_half(vec_s32 out[8], const vec_s16 v[8], int low, int few,
                                         vec_s32 round, vec_u32 shift, vec_s16 not_only_first)
{
    const vec_u32 sh14 = vec_splat_u32(14);
    const vec_float odd_upper = vec_ld(0, simple_odd[0]),  odd_rest = vec_ld(0, simple_odd[1]);
    const vec_float even_upper = vec_ld(0, simple_even[0]), even_rest = vec_ld(0, simple_even[1]);
    const vec_float u1 = SPLAT_FLOAT(odd_upper, 0), u3 = SPLAT_FLOAT(odd_upper, 1);
    const vec_float u5 = SPLAT_FLOAT(odd_upper, 2), u7 = SPLAT_FLOAT(odd_upper, 3);
    const vec_float r1 = SPLAT_FLOAT(odd_rest, 0),  r3 = SPLAT_FLOAT(odd_rest, 1);
    const vec_float r5 = SPLAT_FLOAT(odd_rest, 2),  r7 = SPLAT_FLOAT(odd_rest, 3);
    const vec_float u2 = SPLAT_FLOAT(even_upper, 0), u6 = SPLAT_FLOAT(even_upper, 1);
    const vec_float r2 = SPLAT_FLOAT(even_rest, 0),  r6 = SPLAT_FLOAT(even_rest, 1);
    const vec_float x1 = half_float(v[1], low), x3 = half_float(v[3], low);
    const vec_float x2 = half_float(v[2], low);
    const vec_s32 x0 = half(v[0], low), x0w = half(vec_and(v[0], not_only_first), low);
    Sum p = mul(x2, u2, r2), q = mul(x2, u6, r6);
    Sum b0 = mul_add(mul(x1, u1, r1), x3, u3, r3);
    Sum b1 = mul_sub(mul(x1, u3, r3), x3, u7, r7);
    Sum b2 = mul_sub(mul(x1, u5, r5), x3, u1, r1);
    Sum b3 = mul_sub(mul(x1, u7, r7), x3, u5, r5);
    vec_s32 e0 = vec_add(vec_sub(vec_sl(x0, sh14), x0w), round), e1 = e0;
    vec_s32 pi, qi, a0, a1, a2, a3, o0, o1, o2, o3;

    if (!few) {
        const vec_float x5 = half_float(v[5], low), x6 = half_float(v[6], low), x7 = half_float(v[7], low);
        const vec_s32 x4 = half(v[4], low), x4w = vec_sub(vec_sl(x4, sh14), x4);

        e0 = vec_add(e0, x4w);
        e1 = vec_sub(e1, x4w);
        p  = mul_add(p, x6, u6, r6);
        q  = mul_sub(q, x6, u2, r2);
        b0 = mul_add(mul_add(b0, x5, u5, r5), x7, u7, r7);
        b1 = mul_sub(mul_sub(b1, x5, u1, r1), x7, u5, r5);
        b2 = mul_add(mul_add(b2, x5, u7, r7), x7, u3, r3);
        b3 = mul_sub(mul_add(b3, x5, u3, r3), x7, u1, r1);
    }
    pi = sum_int(p);
    qi = sum_int(q);
    a0 = vec_add(e0, pi);
    a1 = vec_add(e1, qi);
    a2 = vec_sub(e1, qi);
    a3 = vec_sub(e0, pi);
    o0 = sum_int(b0);
    o1 = sum_int(b1);
    o2 = sum_int(b2);
    o3 = sum_int(b3);
    out[0] = vec_sra(vec_add(a0, o0), shift);
    out[1] = vec_sra(vec_add(a1, o1), shift);
    out[2] = vec_sra(vec_add(a2, o2), shift);
    out[3] = vec_sra(vec_add(a3, o3), shift);
    out[4] = vec_sra(vec_sub(a3, o3), shift);
    out[5] = vec_sra(vec_sub(a2, o2), shift);
    out[6] = vec_sra(vec_sub(a1, o1), shift);
    out[7] = vec_sra(vec_sub(a0, o0), shift);
}

static av_always_inline void simple_passes(vec_s16 v[8], int quarter)
{
    const vec_s16 zero = vec_splat_s16(0);
    const vec_s32 row_round = vec_sl(vec_splat_s32(1), vec_splat_u32(10));
    const vec_u32 sh4 = vec_splat_u32(4);
    /* W4 * 32 = 524256 = (32767 - 1 / 2^4...) : 2^19 - 2^5 */
    const vec_s32 col_round = vec_sub(vec_sl(vec_sl(vec_splat_s32(8), sh4), vec_splat_u32(12)),
                                      vec_sl(vec_splat_s32(2), sh4));
    const vec_u32 row_shift = vec_splat_u32(11), col_shift = (vec_u32)vec_splat_s32(-12); /* 20 */
    vec_s32 h[8], l[8];
    vec_s16 others;

    transpose(v);
    others = vec_or(vec_or(v[1], v[2]), v[3]);
    if (!quarter)
        others = vec_or(vec_or(others, vec_or(v[4], v[5])), vec_or(v[6], v[7]));
    others = (vec_s16)vec_cmpeq(others, zero);
    others = vec_nor(others, others);
    simple_half(h, v, 0, quarter, row_round, row_shift, others);
    if (!quarter)
        simple_half(l, v, 1, 0, row_round, row_shift, others);
    /* the C code keeps the low 16 bits of a row's results */
    for (int i = 0; i < 8; i++)
        v[i] = quarter ? (vec_s16)vec_pack(h[i], (vec_s32)zero) : (vec_s16)vec_pack(h[i], l[i]);
    transpose(v);
    others = vec_splat_s16(-1);
    simple_half(h, v, 0, quarter, col_round, col_shift, others);
    simple_half(l, v, 1, quarter, col_round, col_shift, others);
    for (int i = 0; i < 8; i++)
        v[i] = vec_packs(h[i], l[i]);
}

static av_always_inline void simple(vec_s16 v[8], const int16_t *block)
{
    load_block(v, block);
    if (is_quarter(v))
        simple_passes(v, 1);
    else
        simple_passes(v, 0);
}

static void simple_idct_vmx128(int16_t *block)
{
    vec_s16 v[8];

    simple(v, block);
    store_block(block, v);
}

static void simple_idct_put_vmx128(uint8_t *dest, ptrdiff_t line_size, int16_t *block)
{
    vec_s16 v[8];

    if (!IS_ALIGNED(dest, line_size)) {
        ff_simple_idct_put_int16_8bit(dest, line_size, block);
        return;
    }
    simple(v, block);
    put(dest, line_size, v);
}

static void simple_idct_add_vmx128(uint8_t *dest, ptrdiff_t line_size, int16_t *block)
{
    vec_s16 v[8];

    if (!IS_ALIGNED(dest, line_size)) {
        ff_simple_idct_add_int16_8bit(dest, line_size, block);
        return;
    }
    simple(v, block);
    add(dest, line_size, v);
}

#undef W1
#undef W2
#undef W3
#undef W4
#undef W5
#undef W6
#undef W7

/**********************************************************************/
/* WMV 8's */

#if CONFIG_WMV2DSP
#define W1 2841
#define W2 2676
#define W3 2408
#define W5 1609
#define W6 1108
#define W7 565

static const DECLARE_ALIGNED(16, float, wmv2_odd)[2][4]  = WEIGHTS(W1, W3, W5, W7);
static const DECLARE_ALIGNED(16, float, wmv2_even)[2][4] = WEIGHTS(W2, W6, 0, 0);

/* (181 * v + 128) >> 8 */
static av_always_inline vec_s32 wmv2_times_181(vec_s32 v)
{
    const vec_s32 v5   = vec_add(v, vec_sl(v, vec_splat_u32(2)));                   /* 5 */
    const vec_s32 v176 = vec_sl(vec_add(vec_add(v5, v5), v), vec_splat_u32(4));     /* 11 * 16 */
    const vec_s32 round = vec_sl(vec_splat_s32(8), vec_splat_u32(4));

    return vec_sra(vec_add(vec_add(v5, v176), round), vec_splat_u32(8));
}

static av_always_inline void wmv2_half(vec_s32 out[8], const vec_s16 v[8], int low, int few, int col)
{
    const vec_float odd_upper = vec_ld(0, wmv2_odd[0]),  odd_rest = vec_ld(0, wmv2_odd[1]);
    const vec_float even_upper = vec_ld(0, wmv2_even[0]), even_rest = vec_ld(0, wmv2_even[1]);
    const vec_float u1 = SPLAT_FLOAT(odd_upper, 0), u3 = SPLAT_FLOAT(odd_upper, 1);
    const vec_float u5 = SPLAT_FLOAT(odd_upper, 2), u7 = SPLAT_FLOAT(odd_upper, 3);
    const vec_float r1 = SPLAT_FLOAT(odd_rest, 0),  r3 = SPLAT_FLOAT(odd_rest, 1);
    const vec_float r5 = SPLAT_FLOAT(odd_rest, 2),  r7 = SPLAT_FLOAT(odd_rest, 3);
    const vec_float u2 = SPLAT_FLOAT(even_upper, 0), u6 = SPLAT_FLOAT(even_upper, 1);
    const vec_float r2 = SPLAT_FLOAT(even_rest, 0),  r6 = SPLAT_FLOAT(even_rest, 1);
    const vec_float x1 = half_float(v[1], low), x2 = half_float(v[2], low), x3 = half_float(v[3], low);
    const vec_s32 x0 = half(v[0], low);
    const vec_s32 round = col ? vec_sl(vec_splat_s32(2), vec_splat_u32(12)) : vec_sl(vec_splat_s32(8), vec_splat_u32(4));
    const vec_u32 shift = col ? vec_splat_u32(14) : vec_splat_u32(8);
    /* the C code's a0 to a7; W0 is 2048 */
    const vec_u32 first = col ? vec_splat_u32(8) : vec_splat_u32(11);
    vec_s32 a0 = vec_sl(x0, first), a4 = a0, a1, a2, a3, a5, a6, a7, d, e, s1, s2, t;
    Sum p1 = mul(x1, u1, r1), p7 = mul(x1, u7, r7), p5 = mul(x3, u3, r3), p3 = mul(x3, u5, r5);
    Sum p2 = mul(x2, u2, r2), p6 = mul(x2, u6, r6);

    if (!few) {
        const vec_float x5 = half_float(v[5], low), x6 = half_float(v[6], low), x7 = half_float(v[7], low);
        const vec_s32 x4 = vec_sl(half(v[4], low), first);

        a0 = vec_add(a0, x4);
        a4 = vec_sub(a4, x4);
        p1 = mul_add(p1, x7, u7, r7);
        p7 = mul_sub(p7, x7, u1, r1);
        p5 = mul_add(p5, x5, u5, r5);
        p3 = mul_sub(p3, x5, u3, r3);     /* minus the C code's a3 */
        p2 = mul_add(p2, x6, u6, r6);
        p6 = mul_sub(p6, x6, u2, r2);
    }
    a1 = sum_int(p1);
    a7 = sum_int(p7);
    a5 = sum_int(p5);
    a3 = vec_sub(vec_splat_s32(0), sum_int(p3));
    a2 = sum_int(p2);
    a6 = sum_int(p6);
    if (col) {
        const vec_s32 four = vec_splat_s32(4);
        const vec_u32 three = vec_splat_u32(3);

        a1 = vec_sra(vec_add(a1, four), three);
        a7 = vec_sra(vec_add(a7, four), three);
        a5 = vec_sra(vec_add(a5, four), three);
        a3 = vec_sra(vec_add(a3, four), three);
        a2 = vec_sra(vec_add(a2, four), three);
        a6 = vec_sra(vec_add(a6, four), three);
    }
    d  = vec_sub(a1, a5);
    e  = vec_sub(a7, a3);
    s1 = wmv2_times_181(vec_add(d, e));
    s2 = wmv2_times_181(vec_sub(d, e));
    a0 = vec_add(a0, round);
    a4 = vec_add(a4, round);
    a1 = vec_add(a1, a5);
    a7 = vec_add(a7, a3);
    t  = vec_add(a0, a2);
    out[0] = vec_sra(vec_add(t, a1), shift);
    out[7] = vec_sra(vec_sub(t, a1), shift);
    t  = vec_add(a4, a6);
    out[1] = vec_sra(vec_add(t, s1), shift);
    out[6] = vec_sra(vec_sub(t, s1), shift);
    t  = vec_sub(a4, a6);
    out[2] = vec_sra(vec_add(t, s2), shift);
    out[5] = vec_sra(vec_sub(t, s2), shift);
    t  = vec_sub(a0, a2);
    out[3] = vec_sra(vec_add(t, a7), shift);
    out[4] = vec_sra(vec_sub(t, a7), shift);
}

static av_always_inline void wmv2_passes(vec_s16 v[8], int quarter)
{
    vec_s32 h[8], l[8];

    transpose(v);
    wmv2_half(h, v, 0, quarter, 0);
    if (!quarter)
        wmv2_half(l, v, 1, 0, 0);
    for (int i = 0; i < 8; i++)
        v[i] = (vec_s16)vec_pack(h[i], quarter ? vec_splat_s32(0) : l[i]);
    transpose(v);
    wmv2_half(h, v, 0, quarter, 1);
    wmv2_half(l, v, 1, quarter, 1);
    for (int i = 0; i < 8; i++)
        v[i] = (vec_s16)vec_pack(h[i], l[i]);
}

static av_always_inline void wmv2(vec_s16 v[8], const int16_t *block)
{
    load_block(v, block);
    if (is_quarter(v))
        wmv2_passes(v, 1);
    else
        wmv2_passes(v, 0);
}

static void wmv2_idct_put_vmx128(uint8_t *dest, ptrdiff_t line_size, int16_t *block)
{
    vec_s16 v[8];

    wmv2(v, block);
    put(dest, line_size, v);
}

static void wmv2_idct_add_vmx128(uint8_t *dest, ptrdiff_t line_size, int16_t *block)
{
    vec_s16 v[8];

    wmv2(v, block);
    add(dest, line_size, v);
}

av_cold void ff_wmv2dsp_init_vmx128(IDCTDSPContext *c)
{
    c->idct_put = wmv2_idct_put_vmx128;
    c->idct_add = wmv2_idct_add_vmx128;
}

#undef W1
#undef W2
#undef W3
#undef W5
#undef W6
#undef W7
#endif /* CONFIG_WMV2DSP */

/**********************************************************************/
/* Xvid's */

#if CONFIG_MPEG4_DECODER
/* The weights 1 to 7 of rows 0 to 3 and 4 to 7: the rows' tables are 04, 17, 26,
 * 35, 04, 35, 26 and 17 in xvididct.c. */
static const DECLARE_ALIGNED(16, float, xvid_weights)[2][7][2][4] = {
    {
        WEIGHTS(22725, 31521, 29692, 26722),
        WEIGHTS(21407, 29692, 27969, 25172),
        WEIGHTS(19266, 26722, 25172, 22654),
        WEIGHTS(16384, 22725, 21407, 19266),
        WEIGHTS(12873, 17855, 16819, 15137),
        WEIGHTS( 8867, 12299, 11585, 10426),
        WEIGHTS( 4520,  6270,  5906,  5315),
    }, {
        WEIGHTS(22725, 26722, 29692, 31521),
        WEIGHTS(21407, 25172, 27969, 29692),
        WEIGHTS(19266, 22654, 25172, 26722),
        WEIGHTS(16384, 19266, 21407, 22725),
        WEIGHTS(12873, 15137, 16819, 17855),
        WEIGHTS( 8867, 10426, 11585, 12299),
        WEIGHTS( 4520,  5315,  5906,  6270),
    }
};

static const DECLARE_ALIGNED(16, int32_t, xvid_rounds)[2][4] = {
    { 65536, 3597, 2260, 1203 },
    { 0, 120, 512, 512 },
};

static av_always_inline void xvid_rows(vec_s32 out[8], const vec_s16 v[8], int low, int few)
{
#define UPPER_OF(n) vec_ld(0, xvid_weights[low][n - 1][0])
#define REST_OF(n)  vec_ld(0, xvid_weights[low][n - 1][1])
    const vec_float u1 = UPPER_OF(1), u2 = UPPER_OF(2), u3 = UPPER_OF(3), u4 = UPPER_OF(4);
    const vec_float u5 = UPPER_OF(5), u6 = UPPER_OF(6), u7 = UPPER_OF(7);
    const vec_float r1 = REST_OF(1), r2 = REST_OF(2), r3 = REST_OF(3), r4 = REST_OF(4);
    const vec_float r5 = REST_OF(5), r6 = REST_OF(6), r7 = REST_OF(7);
    const vec_s32 round = vec_ld(0, xvid_rounds[low]);
    const vec_u32 shift = vec_splat_u32(11);
    const vec_float x1 = half_float(v[1], low), x2 = half_float(v[2], low), x3 = half_float(v[3], low);
    Sum p = mul(x2, u2, r2), q = mul(x2, u6, r6);
    Sum b0 = mul_add(mul(x1, u1, r1), x3, u3, r3);
    Sum b1 = mul_sub(mul(x1, u3, r3), x3, u7, r7);
    Sum b2 = mul_sub(mul(x1, u5, r5), x3, u1, r1);
    Sum b3 = mul_sub(mul(x1, u7, r7), x3, u5, r5);
    vec_s32 e0 = vec_add(sum_int(mul(half_float(v[0], low), u4, r4)), round), e1 = e0;
    vec_s32 pi, qi, a0, a1, a2, a3, o0, o1, o2, o3;

    if (!few) {
        const vec_float x5 = half_float(v[5], low), x6 = half_float(v[6], low), x7 = half_float(v[7], low);
        const vec_s32 x4 = sum_int(mul(half_float(v[4], low), u4, r4));

        e0 = vec_add(e0, x4);
        e1 = vec_sub(e1, x4);
        p  = mul_add(p, x6, u6, r6);
        q  = mul_sub(q, x6, u2, r2);
        b0 = mul_add(mul_add(b0, x5, u5, r5), x7, u7, r7);
        b1 = mul_sub(mul_sub(b1, x5, u1, r1), x7, u5, r5);
        b2 = mul_add(mul_add(b2, x5, u7, r7), x7, u3, r3);
        b3 = mul_sub(mul_add(b3, x5, u3, r3), x7, u1, r1);
    }
    pi = sum_int(p);
    qi = sum_int(q);
    a0 = vec_add(e0, pi);
    a1 = vec_add(e1, qi);
    a2 = vec_sub(e1, qi);
    a3 = vec_sub(e0, pi);
    o0 = sum_int(b0);
    o1 = sum_int(b1);
    o2 = sum_int(b2);
    o3 = sum_int(b3);
    out[0] = vec_sra(vec_add(a0, o0), shift);
    out[1] = vec_sra(vec_add(a1, o1), shift);
    out[2] = vec_sra(vec_add(a2, o2), shift);
    out[3] = vec_sra(vec_add(a3, o3), shift);
    out[4] = vec_sra(vec_sub(a3, o3), shift);
    out[5] = vec_sra(vec_sub(a2, o2), shift);
    out[6] = vec_sra(vec_sub(a1, o1), shift);
    out[7] = vec_sra(vec_sub(a0, o0), shift);
}

static const DECLARE_ALIGNED(16, float, xvid_tangents)[2][4] = WEIGHTS(0x32EC, 0x6A0A, 0xAB0E, 0);

/* 2 * ((0x5A82 * v) >> 16) */
static av_always_inline vec_s32 xvid_times_sqrt2(vec_s32 v)
{
    /* 0x5A82 = 0x5A80 + 2 = 181 * 128 + 2 */
    const vec_s32 v5   = vec_add(v, vec_sl(v, vec_splat_u32(2)));
    const vec_s32 v181 = vec_add(v5, vec_sl(vec_add(vec_add(v5, v5), v), vec_splat_u32(4)));
    const vec_s32 all  = vec_add(vec_sl(v181, vec_splat_u32(7)), vec_add(v, v));
    const vec_s32 high = vec_sra(all, (vec_u32)vec_splat_s32(-16));

    return vec_add(high, high);
}

static av_always_inline void xvid_cols(vec_s32 out[8], const vec_s16 v[8], int low, int few)
{
    const vec_u32 sh16 = (vec_u32)vec_splat_s32(-16), sh6 = vec_splat_u32(6);
    const vec_float upper = vec_ld(0, xvid_tangents[0]), rest = vec_ld(0, xvid_tangents[1]);
    const vec_float u1 = SPLAT_FLOAT(upper, 0), r1 = SPLAT_FLOAT(rest, 0);
    const vec_float u2 = SPLAT_FLOAT(upper, 1), r2 = SPLAT_FLOAT(rest, 1);
    const vec_float u3 = SPLAT_FLOAT(upper, 2), r3 = SPLAT_FLOAT(rest, 2);
#define TIMES(x, n) vec_sra(sum_int(mul(vec_ctf(x, 0), u##n, r##n)), sh16)
    const vec_s32 x0 = half(v[0], low), x1 = half(v[1], low), x2 = half(v[2], low), x3 = half(v[3], low);
    vec_s32 t0 = x1, t1 = TIMES(x1, 1), t2 = x3, t3 = TIMES(x3, 3), e0 = x0, e1 = x0, f0 = x2, f1 = TIMES(x2, 2);
    vec_s32 o0, o1, o2, o3, s, d, a0, a1, a2, a3;

    if (!few) {
        const vec_s32 x4 = half(v[4], low), x5 = half(v[5], low), x6 = half(v[6], low), x7 = half(v[7], low);

        t0 = vec_add(t0, TIMES(x7, 1));
        t1 = vec_sub(t1, x7);
        t2 = vec_add(t2, TIMES(x5, 3));
        t3 = vec_sub(t3, x5);
        f0 = vec_add(f0, TIMES(x6, 2));
        f1 = vec_sub(f1, x6);
        e0 = vec_add(x0, x4);
        e1 = vec_sub(x0, x4);
    }
    o0 = vec_add(t0, t2);
    o3 = vec_sub(t1, t3);
    s  = vec_sub(t0, t2);
    d  = vec_add(t1, t3);
    o1 = xvid_times_sqrt2(vec_add(s, d));
    o2 = xvid_times_sqrt2(vec_sub(s, d));
    a0 = vec_add(e0, f0);
    a3 = vec_sub(e0, f0);
    a1 = vec_add(e1, f1);
    a2 = vec_sub(e1, f1);
    out[0] = vec_sra(vec_add(a0, o0), sh6);
    out[7] = vec_sra(vec_sub(a0, o0), sh6);
    out[1] = vec_sra(vec_add(a1, o1), sh6);
    out[6] = vec_sra(vec_sub(a1, o1), sh6);
    out[2] = vec_sra(vec_add(a2, o2), sh6);
    out[5] = vec_sra(vec_sub(a2, o2), sh6);
    out[3] = vec_sra(vec_add(a3, o3), sh6);
    out[4] = vec_sra(vec_sub(a3, o3), sh6);
}

static av_always_inline void xvid_passes(vec_s16 v[8], int quarter)
{
    vec_s32 h[8], l[8];

    transpose(v);
    xvid_rows(h, v, 0, quarter);
    /* rows 4 to 7 round to 0 when they are */
    if (!quarter)
        xvid_rows(l, v, 1, 0);
    for (int i = 0; i < 8; i++)
        v[i] = (vec_s16)vec_pack(h[i], quarter ? vec_splat_s32(0) : l[i]);
    transpose(v);
    xvid_cols(h, v, 0, quarter);
    xvid_cols(l, v, 1, quarter);
    for (int i = 0; i < 8; i++)
        v[i] = (vec_s16)vec_pack(h[i], l[i]);
}

static av_always_inline void xvid(vec_s16 v[8], int16_t *block)
{
    /* The C code leaves the first row as it is when it has only a first
     * coefficient, and that rounds to 0: -4. */
    if (block[0] == -4 && !(block[1] | block[2] | block[3] | block[4] | block[5] | block[6] | block[7])) {
        ff_xvid_idct(block);
        load_block(v, block);
        return;
    }
    load_block(v, block);
    if (is_quarter(v))
        xvid_passes(v, 1);
    else
        xvid_passes(v, 0);
}

static void xvid_idct_vmx128(int16_t *block)
{
    vec_s16 v[8];

    xvid(v, block);
    store_block(block, v);
}

static void xvid_idct_put_vmx128(uint8_t *dest, ptrdiff_t line_size, int16_t *block)
{
    vec_s16 v[8];

    xvid(v, block);
    put(dest, line_size, v);
}

static void xvid_idct_add_vmx128(uint8_t *dest, ptrdiff_t line_size, int16_t *block)
{
    vec_s16 v[8];

    xvid(v, block);
    add(dest, line_size, v);
}
#endif /* CONFIG_MPEG4_DECODER */

av_cold void ff_idctdsp_init_vmx128(IDCTDSPContext *c)
{
    if (c->idct == ff_simple_idct_int16_8bit) {
        c->idct     = simple_idct_vmx128;
        c->idct_put = simple_idct_put_vmx128;
        c->idct_add = simple_idct_add_vmx128;
#if CONFIG_MPEG4_DECODER
    } else if (c->idct == ff_xvid_idct) {
        c->idct     = xvid_idct_vmx128;
        c->idct_put = xvid_idct_put_vmx128;
        c->idct_add = xvid_idct_add_vmx128;
#endif
    }
}

#endif /* HAVE_VMX128 */
