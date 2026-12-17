/*
 * VP9 DSP functions in VMX128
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

/*
 * For the Xbox 360's Xenon, whose VMX128 lacks AltiVec's integer vector
 * multiplies but has a fast float multiply-add. The results are the C
 * functions', bit for bit.
 */

#include "config.h"

#include "libavutil/attributes.h"
#include "libavutil/common.h"
#include "libavutil/mem_internal.h"
#include "libavcodec/vp9data.h"
#include "libavcodec/vp9dsp.h"
#include "vmx128.h"
#include "vp9dsp_vmx128.h"

#if HAVE_VMX128

#define SPLATW(v, n) ((vec_f)SPLAT_WORD(v, n))

/* Motion compensation: 8 taps, whose sum, in 128ths of a pixel, takes 19 bits
 * at most (10-bit video) and so is exact in floats with 24, as are a half more
 * and its floor: (sum + 64) >> 7. */

#define STRIP 16            /* pixels of a row done at a time */
#define MAX_ROWS (64 + 7)

DECLARE_ALIGNED(16, static float, filters)[3][16][8];   /* ff_vp9_subpel_filters / 128 */

typedef struct Taps {
    vec_f c[8];
} Taps;

static av_always_inline Taps taps(const float *f)
{
    const vec_f a = vec_ld(0, f), b = vec_ld(16, f);
    return (Taps) { { SPLATW(a, 0), SPLATW(a, 1), SPLATW(a, 2), SPLATW(a, 3),
                      SPLATW(b, 0), SPLATW(b, 1), SPLATW(b, 2), SPLATW(b, 3) } };
}

static av_always_inline vec_f half(void)
{
    return vec_ctf(vec_splat_u32(1), 1);
}

/* n vectors of 4 pixels from s, at any alignment, as floats. */
static av_always_inline void load_floats(vec_f *d, const uint8_t *s, int n, const int high)
{
    const vec_u8 zero = vec_splat_u8(0), align = vec_lvsl(0, s);
    const int last = n * (high ? 8 : 4) - 1;
    vec_u8 v = vec_ld(0, s);
#pragma GCC unroll 3
    for (int i = 0; i < n; i += high ? 2 : 4) {
        const vec_u8 next = vec_ld(FFMIN(4 * i * (high ? 2 : 1) + 16, last), s);
        const vec_u8 b = vec_perm(v, next, align);
        const vec_u16 h = high ? (vec_u16)b : (vec_u16)vec_mergeh(zero, b);
        v = next;
        d[i] = vec_ctf((vec_u32)vec_mergeh((vec_u16)zero, h), 0);
        if (i + 1 < n)
            d[i + 1] = vec_ctf((vec_u32)vec_mergel((vec_u16)zero, h), 0);
        if (!high && i + 2 < n) {
            const vec_u16 l = (vec_u16)vec_mergel(zero, b);
            d[i + 2] = vec_ctf((vec_u32)vec_mergeh((vec_u16)zero, l), 0);
            if (i + 3 < n)
                d[i + 3] = vec_ctf((vec_u32)vec_mergel((vec_u16)zero, l), 0);
        }
    }
}

/* n vectors of 4 filtered pixels, not below 0 but not rounded down, into the
 * picture at d, which is aligned to them. */
static av_always_inline void store_floats(uint8_t *d, const vec_f *s, int n, const int high, const int avg)
{
    vec_u16 h[2];
    h[0] = vec_packsu(vec_ctu(s[0], 0), vec_ctu(s[n > 1], 0));
    h[1] = n > 2 ? vec_packsu(vec_ctu(s[2], 0), vec_ctu(s[3], 0)) : h[0];
    if (high) {
        const vec_u16 max = vec_sr(vec_splat_u16(-1), vec_splat_u16(6));
#pragma GCC unroll 2
        for (int i = 0; i < (n + 1) / 2; i++) {
            vec_u16 v = vec_min(h[i], max);
            if (avg)
                v = vec_avg(v, vec_ld(16 * i, (const uint16_t *)d));
            if (n > 1) {
                vec_st(v, 16 * i, (uint16_t *)d);
            } else {
                vec_ste((vec_u32)v, 0, (uint32_t *)d);
                vec_ste((vec_u32)v, 4, (uint32_t *)d);
            }
        }
    } else {
        vec_u8 v = vec_packsu(h[0], h[1]);
        if (avg)
            v = vec_avg(v, vec_ld(0, d));
        if (n == 4) {
            vec_st(v, 0, d);
        } else {
            vec_ste((vec_u32)v, 0, (uint32_t *)d);
            if (n == 2)
                vec_ste((vec_u32)v, 4, (uint32_t *)d);
        }
    }
}

/* The sums of n vectors of pixels, TAP(k, i) being those tap k takes for
 * vector i, plus a half. Two to a vector, as each step waits for the last. */
#define FILTER(sum, t, n, TAP)                                                   \
    do {                                                                         \
        vec_f odd_[4];                                                           \
        _Pragma("GCC unroll 4")                                                  \
        for (int i_ = 0; i_ < (n); i_++) {                                       \
            sum[i_]  = vec_madd((t).c[0], TAP(0, i_), half());                   \
            odd_[i_] = vec_madd((t).c[4], TAP(4, i_), (vec_f)vec_splat_u32(0));  \
        }                                                                        \
        _Pragma("GCC unroll 3")                                                  \
        for (int k_ = 1; k_ < 4; k_++) {                                         \
            _Pragma("GCC unroll 4")                                              \
            for (int i_ = 0; i_ < (n); i_++) {                                   \
                sum[i_]  = vec_madd((t).c[k_], TAP(k_, i_), sum[i_]);            \
                odd_[i_] = vec_madd((t).c[k_ + 4], TAP(k_ + 4, i_), odd_[i_]);   \
            }                                                                    \
        }                                                                        \
        _Pragma("GCC unroll 4")                                                  \
        for (int i_ = 0; i_ < (n); i_++)                                         \
            sum[i_] = vec_add(sum[i_], odd_[i_]);                                \
    } while (0)

/* Pixels k to k + 3 of vectors that follow each other. */
static av_always_inline vec_f from_pixel(const vec_f *v, int k)
{
    switch (k & 3) {
    case 0:  return v[k >> 2];
    case 1:  return vec_sld(v[k >> 2], v[(k >> 2) + 1], 4);
    case 2:  return vec_sld(v[k >> 2], v[(k >> 2) + 1], 8);
    default: return vec_sld(v[k >> 2], v[(k >> 2) + 1], 12);
    }
}

static av_always_inline void filter_h(vec_f *sum, const uint8_t *src, const Taps *t, int n, const int high)
{
    vec_f in[6];
    load_floats(in, src - (3 << high), n + 2, high);
#define TAP_H(k, i) from_pixel(in, (k) + 4 * (i))
    FILTER(sum, *t, n, TAP_H);
}

/* A strip of n vectors across and h rows. */
static av_always_inline void strip(uint8_t *dst, ptrdiff_t dst_stride, const uint8_t *src, ptrdiff_t src_stride,
                                   int h, const float *fx, const float *fy, int n, const int high, const int avg)
{
    vec_f rows[MAX_ROWS * 4], sum[4];
    Taps t;

    if (fx) {
        t = taps(fx);
        if (!fy) {
            do {
                filter_h(sum, src, &t, n, high);
                store_floats(dst, sum, n, high, avg);
                src += src_stride;
                dst += dst_stride;
            } while (--h);
            return;
        }
    }

    src -= 3 * src_stride;
    for (int y = 0; y < h + 7; y++) {
        vec_f *row = rows + y * n;
        if (fx) {
            /* Rounded and clipped, as the C functions keep pixels between the passes. */
            const vec_f max = vec_ctf(high ? vec_sr(vec_splat_u32(-1), vec_sub(vec_splat_u32(11), vec_splat_u32(-11)))
                                           : vec_sr(vec_splat_u32(-1), vec_sub(vec_splat_u32(12), vec_splat_u32(-12))), 0);
            filter_h(sum, src, &t, n, high);
#pragma GCC unroll 4
            for (int i = 0; i < n; i++)
                vec_st(vec_min(vec_max(vec_floor(sum[i]), (vec_f)vec_splat_u32(0)), max), 16 * i, (float *)row);
        } else {
            load_floats(sum, src, n, high);
#pragma GCC unroll 4
            for (int i = 0; i < n; i++)
                vec_st(sum[i], 16 * i, (float *)row);
        }
        src += src_stride;
    }

    t = taps(fy);
    for (int y = 0; y < h; y++) {
        const float *row = (const float *)(rows + y * n);
#define TAP_V(k, i) vec_ld(16 * ((k) * n + (i)), row)
        FILTER(sum, t, n, TAP_V);
        store_floats(dst, sum, n, high, avg);
        dst += dst_stride;
    }
}

static av_always_inline void mc(uint8_t *dst, ptrdiff_t dst_stride, const uint8_t *src, ptrdiff_t src_stride,
                                int w, int h, const float *fx, const float *fy, const int high, const int avg)
{
    const int n = FFMIN(w, STRIP) / 4;
    for (int x = 0; x < w; x += STRIP)
        strip(dst + (x << high), dst_stride, src + (x << high), src_stride, h, fx, fy, n, high, avg);
}

/* The three directions of a size (4, 8, or 16 and up) of put or avg. */
#define MC_SIZE(op, avg, size, width, high, bits)                                                          \
static av_noinline void op##_h##size##_##bits(uint8_t *dst, ptrdiff_t dst_stride, const uint8_t *src,      \
                                              ptrdiff_t src_stride, int w, int h, const float *fx)         \
{                                                                                                          \
    mc(dst, dst_stride, src, src_stride, width, h, fx, NULL, high, avg);                                   \
}                                                                                                          \
static av_noinline void op##_v##size##_##bits(uint8_t *dst, ptrdiff_t dst_stride, const uint8_t *src,      \
                                              ptrdiff_t src_stride, int w, int h, const float *fy)         \
{                                                                                                          \
    mc(dst, dst_stride, src, src_stride, width, h, NULL, fy, high, avg);                                   \
}                                                                                                          \
static av_noinline void op##_hv##size##_##bits(uint8_t *dst, ptrdiff_t dst_stride, const uint8_t *src,     \
                                               ptrdiff_t src_stride, int w, int h, const float *fx,        \
                                               const float *fy)                                            \
{                                                                                                          \
    mc(dst, dst_stride, src, src_stride, width, h, fx, fy, high, avg);                                     \
}

#define MC_SIZES(op, avg, high, bits)                                                                      \
    MC_SIZE(op, avg, 4, 4, high, bits)                                                                     \
    MC_SIZE(op, avg, 8, 8, high, bits)                                                                     \
    MC_SIZE(op, avg, 16, w, high, bits)

MC_SIZES(put, 0, 0, 8)
MC_SIZES(avg, 1, 0, 8)
MC_SIZES(put, 0, 1, 10)
MC_SIZES(avg, 1, 1, 10)

/* VP9DSPContext's functions: a width and a filter each. */
#define MC_FN(op, size, w, type, bits)                                                                     \
static void op##_##type##_##w##h_##bits(uint8_t *dst, ptrdiff_t dst_stride, const uint8_t *src,            \
                                        ptrdiff_t src_stride, int h, int mx, int my)                       \
{                                                                                                          \
    op##_h##size##_##bits(dst, dst_stride, src, src_stride, w, h, filters[type][mx]);                      \
}                                                                                                          \
static void op##_##type##_##w##v_##bits(uint8_t *dst, ptrdiff_t dst_stride, const uint8_t *src,            \
                                        ptrdiff_t src_stride, int h, int mx, int my)                       \
{                                                                                                          \
    op##_v##size##_##bits(dst, dst_stride, src, src_stride, w, h, filters[type][my]);                      \
}                                                                                                          \
static void op##_##type##_##w##hv_##bits(uint8_t *dst, ptrdiff_t dst_stride, const uint8_t *src,           \
                                         ptrdiff_t src_stride, int h, int mx, int my)                      \
{                                                                                                          \
    op##_hv##size##_##bits(dst, dst_stride, src, src_stride, w, h, filters[type][mx], filters[type][my]);  \
}

#define MC_FNS3(op, size, w, bits)                                                                         \
    MC_FN(op, size, w, FILTER_8TAP_SMOOTH, bits)                                                           \
    MC_FN(op, size, w, FILTER_8TAP_REGULAR, bits)                                                          \
    MC_FN(op, size, w, FILTER_8TAP_SHARP, bits)
#define MC_FNS(op, bits)                                                                                   \
    MC_FNS3(op, 16, 64, bits) MC_FNS3(op, 16, 32, bits) MC_FNS3(op, 16, 16, bits)                          \
    MC_FNS3(op, 8, 8, bits) MC_FNS3(op, 4, 4, bits)

MC_FNS(put, 8)
MC_FNS(avg, 8)
MC_FNS(put, 10)
MC_FNS(avg, 10)

#define MC_SET1(i, w, type, a, op, bits)                                                                   \
    dsp->mc[i][type][a][1][0] = op##_##type##_##w##h_##bits;                                               \
    dsp->mc[i][type][a][0][1] = op##_##type##_##w##v_##bits;                                               \
    dsp->mc[i][type][a][1][1] = op##_##type##_##w##hv_##bits;
#define MC_SET3(i, w, a, op, bits)                                                                         \
    MC_SET1(i, w, FILTER_8TAP_SMOOTH, a, op, bits)                                                         \
    MC_SET1(i, w, FILTER_8TAP_REGULAR, a, op, bits)                                                        \
    MC_SET1(i, w, FILTER_8TAP_SHARP, a, op, bits)
#define MC_SET(a, op, bits)                                                                                \
    MC_SET3(0, 64, a, op, bits) MC_SET3(1, 32, a, op, bits) MC_SET3(2, 16, a, op, bits)                    \
    MC_SET3(3, 8, a, op, bits) MC_SET3(4, 4, a, op, bits)

/* Whole-pixel motion compensation, and its average with what is there. */

static av_always_inline void copy(uint8_t *dst, ptrdiff_t dst_stride, const uint8_t *src, ptrdiff_t src_stride,
                                  int bytes, int h, const int high, const int avg)
{
    do {
        const vec_u8 align = vec_lvsl(0, src);
        vec_u8 v = vec_ld(0, src);
#pragma GCC unroll 8
        for (int x = 0; x < bytes; x += 16) {
            const vec_u8 next = vec_ld(x + FFMIN(bytes, 16) - !!(x + 16 >= bytes), src);
            vec_u8 b = vec_perm(v, next, align);
            v = next;
            if (bytes == 8)
                b = vec_sld(vec_sld(b, b, 8), b, 8);
            if (avg)
                b = high ? (vec_u8)vec_avg((vec_u16)b, vec_ld(x, (const uint16_t *)dst)) : vec_avg(b, vec_ld(x, dst));
            store(dst + x, b, FFMIN(bytes, 16));
        }
        src += src_stride;
        dst += dst_stride;
    } while (--h);
}

#define COPY_FN(op, avg, bytes, high)                                                                      \
static void op##bytes##_##high##_vmx128(uint8_t *dst, ptrdiff_t dst_stride, const uint8_t *src,            \
                                        ptrdiff_t src_stride, int h, int mx, int my)                       \
{                                                                                                          \
    copy(dst, dst_stride, src, src_stride, bytes, h, high, avg);                                           \
}
COPY_FN(copy, 0, 8, 0)
COPY_FN(copy, 0, 16, 0)
COPY_FN(copy, 0, 32, 0)
COPY_FN(copy, 0, 64, 0)
COPY_FN(copy, 0, 128, 0)
COPY_FN(avg, 1, 8, 0)
COPY_FN(avg, 1, 16, 0)
COPY_FN(avg, 1, 32, 0)
COPY_FN(avg, 1, 64, 0)
COPY_FN(avg, 1, 8, 1)
COPY_FN(avg, 1, 16, 1)
COPY_FN(avg, 1, 32, 1)
COPY_FN(avg, 1, 64, 1)
COPY_FN(avg, 1, 128, 1)

#define COPY_SET(i, avg, fn)                                                                               \
    for (int f = 0; f < N_FILTERS; f++)                                                                    \
        dsp->mc[i][f][avg][0][0] = fn##_vmx128;

/* The inverse transforms, in floats.
 *
 * Their steps are (a * c + b * d + 8192) >> 14, of inputs of 16 bits (18 in
 * 10-bit video) and constants of 14, too much for a float. The constants are
 * taken as 128 * high + low, and the shift is done in two, of the sum of the low
 * products and then with that of the high ones: floors of exact numbers both. */

#define FLOATS(x) ((vec_f) { (x), (x), (x), (x) })
#define ZERO_F    ((vec_f)vec_splat_u32(0))

typedef struct Sum {
    vec_f high, low;    /* both / 128 */
} Sum;

static av_always_inline vec_f mla(vec_f sum, vec_f a, float c)
{
    return c == 0 ? sum : c < 0 ? vec_nmsub(a, FLOATS(-c), sum) : vec_madd(a, FLOATS(c), sum);
}

static av_always_inline Sum sum_add(Sum s, vec_f a, int c)
{
    const int k = FFABS(c), high = (k + 64) >> 7, low = k - high * 128;
    s.high = mla(s.high, a, (c < 0 ? -high : high) / 128.0f);
    s.low  = mla(s.low,  a, (c < 0 ? -low : low) / 128.0f);
    return s;
}

static av_always_inline Sum sum_start(int round)
{
    return (Sum) { ZERO_F, round ? FLOATS(64.0f) : ZERO_F };
}

static av_always_inline vec_f sum_end(Sum s)
{
    return vec_floor(vec_madd(vec_floor(s.low), FLOATS(1 / 128.0f), s.high));
}

/* a * c + b * d, to add to another such; one of the two is rounded. */
static av_always_inline Sum products(vec_f a, int c, vec_f b, int d, int round)
{
    return sum_add(sum_add(sum_start(round), b, d), a, c);
}

static av_always_inline vec_f sum_of(Sum a, Sum b)
{
    return sum_end((Sum) { vec_add(a.high, b.high), vec_add(a.low, b.low) });
}

static av_always_inline vec_f difference_of(Sum a, Sum b)
{
    return sum_end((Sum) { vec_sub(a.high, b.high), vec_sub(a.low, b.low) });
}

static av_always_inline vec_f rot(vec_f a, int c, vec_f b, int d)
{
    return sum_end(products(a, c, b, d, 1));
}

static av_always_inline vec_f scale(vec_f a, int c)
{
    return sum_end(sum_add(sum_start(1), a, c));
}

static av_always_inline vec_f negate(vec_f a)
{
    return vec_sub(ZERO_F, a);
}

/* Inputs, every s-th of in, of which only those before nz may not be zero. */
typedef struct Inputs {
    const vec_f *in;
    int s, nz;
} Inputs;

static av_always_inline Sum in_products(Inputs n, int i, int c, int j, int d, int round)
{
    Sum sum = sum_start(round);
    if (j * n.s < n.nz)
        sum = sum_add(sum, n.in[j * n.s], d);
    if (i * n.s < n.nz)
        sum = sum_add(sum, n.in[i * n.s], c);
    return sum;
}

static av_always_inline vec_f in_rot(Inputs n, int i, int c, int j, int d)
{
    return i * n.s < n.nz || j * n.s < n.nz ? sum_end(in_products(n, i, c, j, d, 1)) : ZERO_F;
}

static av_always_inline void idct4(vec_f *o, Inputs n)
{
    const vec_f t0 = 2 * n.s < n.nz ? scale(vec_add(n.in[0], n.in[2 * n.s]), 11585) : scale(n.in[0], 11585);
    const vec_f t1 = 2 * n.s < n.nz ? scale(vec_sub(n.in[0], n.in[2 * n.s]), 11585) : t0;
    const vec_f t2 = in_rot(n, 1,  6270, 3, -15137);
    const vec_f t3 = in_rot(n, 1, 15137, 3,   6270);

    o[0] = vec_add(t0, t3);
    o[1] = vec_add(t1, t2);
    o[2] = vec_sub(t1, t2);
    o[3] = vec_sub(t0, t3);
}

static av_always_inline void idct8(vec_f *o, Inputs n)
{
    vec_f e[4];
    const vec_f t4a = in_rot(n, 1,  3196, 7, -16069);
    const vec_f t5a = in_rot(n, 5, 13623, 3,  -9102);
    const vec_f t6a = in_rot(n, 5,  9102, 3,  13623);
    const vec_f t7a = in_rot(n, 1, 16069, 7,   3196);
    const vec_f t4 = vec_add(t4a, t5a), t5b = vec_sub(t4a, t5a);
    const vec_f t7 = vec_add(t7a, t6a), t6b = vec_sub(t7a, t6a);
    const vec_f t5 = scale(vec_sub(t6b, t5b), 11585);
    const vec_f t6 = scale(vec_add(t6b, t5b), 11585);

    idct4(e, (Inputs) { n.in, n.s * 2, n.nz });
    o[0] = vec_add(e[0], t7);
    o[1] = vec_add(e[1], t6);
    o[2] = vec_add(e[2], t5);
    o[3] = vec_add(e[3], t4);
    o[4] = vec_sub(e[3], t4);
    o[5] = vec_sub(e[2], t5);
    o[6] = vec_sub(e[1], t6);
    o[7] = vec_sub(e[0], t7);
}

static av_always_inline void idct16(vec_f *o, Inputs n)
{
    vec_f e[8], d[8];
    const vec_f t8a  = in_rot(n,  1,  1606, 15, -16305);
    const vec_f t15a = in_rot(n,  1, 16305, 15,   1606);
    const vec_f t9a  = in_rot(n,  9, 12665,  7, -10394);
    const vec_f t14a = in_rot(n,  9, 10394,  7,  12665);
    const vec_f t10a = in_rot(n,  5,  7723, 11, -14449);
    const vec_f t13a = in_rot(n,  5, 14449, 11,   7723);
    const vec_f t11a = in_rot(n, 13, 15679,  3,  -4756);
    const vec_f t12a = in_rot(n, 13,  4756,  3,  15679);
    const vec_f t8  = vec_add(t8a, t9a),   t9  = vec_sub(t8a, t9a);
    const vec_f t10 = vec_sub(t11a, t10a), t11 = vec_add(t11a, t10a);
    const vec_f t12 = vec_add(t12a, t13a), t13 = vec_sub(t12a, t13a);
    const vec_f t14 = vec_sub(t15a, t14a), t15 = vec_add(t15a, t14a);
    const vec_f u9  = rot(t14,   6270, t9,  -15137);
    const vec_f u14 = rot(t14,  15137, t9,    6270);
    const vec_f u10 = rot(t13, -15137, t10,  -6270);
    const vec_f u13 = rot(t13,   6270, t10, -15137);
    const vec_f w10 = vec_sub(u9, u10),  w13 = vec_sub(u14, u13);
    const vec_f w11 = vec_sub(t8, t11),  w12 = vec_sub(t15, t12);

    d[0] = vec_add(t15, t12);
    d[1] = vec_add(u14, u13);
    d[2] = scale(vec_add(w13, w10), 11585);
    d[3] = scale(vec_add(w12, w11), 11585);
    d[4] = scale(vec_sub(w12, w11), 11585);
    d[5] = scale(vec_sub(w13, w10), 11585);
    d[6] = vec_add(u9, u10);
    d[7] = vec_add(t8, t11);

    idct8(e, (Inputs) { n.in, n.s * 2, n.nz });
#pragma GCC unroll 8
    for (int i = 0; i < 8; i++) {
        o[i]      = vec_add(e[i], d[i]);
        o[15 - i] = vec_sub(e[i], d[i]);
    }
}

static av_always_inline void idct32(vec_f *o, Inputs n)
{
    vec_f e[16], d[16];
    const vec_f t16a = in_rot(n,  1,   804, 31, -16364), t31a = in_rot(n,  1, 16364, 31,   804);
    const vec_f t17a = in_rot(n, 17, 12140, 15, -11003), t30a = in_rot(n, 17, 11003, 15, 12140);
    const vec_f t18a = in_rot(n,  9,  7005, 23, -14811), t29a = in_rot(n,  9, 14811, 23,  7005);
    const vec_f t19a = in_rot(n, 25, 15426,  7,  -5520), t28a = in_rot(n, 25,  5520,  7, 15426);
    const vec_f t20a = in_rot(n,  5,  3981, 27, -15893), t27a = in_rot(n,  5, 15893, 27,  3981);
    const vec_f t21a = in_rot(n, 21, 14053, 11,  -8423), t26a = in_rot(n, 21,  8423, 11, 14053);
    const vec_f t22a = in_rot(n, 13,  9760, 19, -13160), t25a = in_rot(n, 13, 13160, 19,  9760);
    const vec_f t23a = in_rot(n, 29, 16207,  3,  -2404), t24a = in_rot(n, 29,  2404,  3, 16207);
    const vec_f t16 = vec_add(t16a, t17a), t17 = vec_sub(t16a, t17a);
    const vec_f t18 = vec_sub(t19a, t18a), t19 = vec_add(t19a, t18a);
    const vec_f t20 = vec_add(t20a, t21a), t21 = vec_sub(t20a, t21a);
    const vec_f t22 = vec_sub(t23a, t22a), t23 = vec_add(t23a, t22a);
    const vec_f t24 = vec_add(t24a, t25a), t25 = vec_sub(t24a, t25a);
    const vec_f t26 = vec_sub(t27a, t26a), t27 = vec_add(t27a, t26a);
    const vec_f t28 = vec_add(t28a, t29a), t29 = vec_sub(t28a, t29a);
    const vec_f t30 = vec_sub(t31a, t30a), t31 = vec_add(t31a, t30a);
    const vec_f u17 = rot(t30,   3196, t17, -16069), u30 = rot(t30, 16069, t17,   3196);
    const vec_f u18 = rot(t29, -16069, t18,  -3196), u29 = rot(t29,  3196, t18, -16069);
    const vec_f u21 = rot(t26,  13623, t21,  -9102), u26 = rot(t26,  9102, t21,  13623);
    const vec_f u22 = rot(t25,  -9102, t22, -13623), u25 = rot(t25, 13623, t22,  -9102);
    const vec_f v16 = vec_add(t16, t19), v19 = vec_sub(t16, t19);
    const vec_f v17 = vec_add(u17, u18), v18 = vec_sub(u17, u18);
    const vec_f v20 = vec_sub(t23, t20), v23 = vec_add(t23, t20);
    const vec_f v21 = vec_sub(u22, u21), v22 = vec_add(u22, u21);
    const vec_f v24 = vec_add(t24, t27), v27 = vec_sub(t24, t27);
    const vec_f v25 = vec_add(u25, u26), v26 = vec_sub(u25, u26);
    const vec_f v28 = vec_sub(t31, t28), v31 = vec_add(t31, t28);
    const vec_f v29 = vec_sub(u30, u29), v30 = vec_add(u30, u29);
    const vec_f w18 = rot(v29,   6270, v18, -15137), w29 = rot(v29, 15137, v18,   6270);
    const vec_f w19 = rot(v28,   6270, v19, -15137), w28 = rot(v28, 15137, v19,   6270);
    const vec_f w20 = rot(v27, -15137, v20,  -6270), w27 = rot(v27,  6270, v20, -15137);
    const vec_f w21 = rot(v26, -15137, v21,  -6270), w26 = rot(v26,  6270, v21, -15137);
    const vec_f x20 = vec_sub(w19, w20), x27 = vec_sub(w28, w27);
    const vec_f x21 = vec_sub(w18, w21), x26 = vec_sub(w29, w26);
    const vec_f x22 = vec_sub(v17, v22), x25 = vec_sub(v30, v25);
    const vec_f x23 = vec_sub(v16, v23), x24 = vec_sub(v31, v24);

    d[ 0] = vec_add(v31, v24);
    d[ 1] = vec_add(v30, v25);
    d[ 2] = vec_add(w29, w26);
    d[ 3] = vec_add(w28, w27);
    d[ 4] = scale(vec_add(x27, x20), 11585);
    d[ 5] = scale(vec_add(x26, x21), 11585);
    d[ 6] = scale(vec_add(x25, x22), 11585);
    d[ 7] = scale(vec_add(x24, x23), 11585);
    d[ 8] = scale(vec_sub(x24, x23), 11585);
    d[ 9] = scale(vec_sub(x25, x22), 11585);
    d[10] = scale(vec_sub(x26, x21), 11585);
    d[11] = scale(vec_sub(x27, x20), 11585);
    d[12] = vec_add(w19, w20);
    d[13] = vec_add(w18, w21);
    d[14] = vec_add(v17, v22);
    d[15] = vec_add(v16, v23);

    idct16(e, (Inputs) { n.in, n.s * 2, n.nz });
#pragma GCC unroll 16
    for (int i = 0; i < 16; i++) {
        o[i]      = vec_add(e[i], d[i]);
        o[31 - i] = vec_sub(e[i], d[i]);
    }
}

static av_always_inline void iadst4(vec_f *o, Inputs n)
{
    const vec_f a = n.in[0], b = n.in[1], c = n.in[2], d = n.in[3];
    const Sum t3 = sum_add(sum_start(0), b, 13377);

    o[0] = sum_of(sum_add(products(a,  5283, c, 15212, 1), d,   9929), t3);
    o[1] = sum_of(sum_add(products(a,  9929, c, -5283, 1), d, -15212), t3);
    o[2] = scale(vec_add(vec_sub(a, c), d), 13377);
    o[3] = difference_of(sum_add(products(a, 15212, c, 9929, 1), d, -5283), t3);
}

static av_always_inline void iadst8(vec_f *o, Inputs n)
{
    const Sum a0 = in_products(n, 7, 16305, 0,   1606, 1), a4 = in_products(n, 3, 10394, 4,  12665, 0);
    const Sum a1 = in_products(n, 7,  1606, 0, -16305, 1), a5 = in_products(n, 3, 12665, 4, -10394, 0);
    const Sum a2 = in_products(n, 5, 14449, 2,   7723, 1), a6 = in_products(n, 1,  4756, 6,  15679, 0);
    const Sum a3 = in_products(n, 5,  7723, 2, -14449, 1), a7 = in_products(n, 1, 15679, 6,  -4756, 0);
    const vec_f t0 = sum_of(a0, a4), t4 = difference_of(a0, a4);
    const vec_f t1 = sum_of(a1, a5), t5 = difference_of(a1, a5);
    const vec_f t2 = sum_of(a2, a6), t6 = difference_of(a2, a6);
    const vec_f t3 = sum_of(a3, a7), t7 = difference_of(a3, a7);
    const Sum b4 = products(t4, 15137, t5,   6270, 1), b6 = products(t7, 15137, t6, -6270, 0);
    const Sum b5 = products(t4,  6270, t5, -15137, 1), b7 = products(t7,  6270, t6, 15137, 0);
    const vec_f u2 = vec_sub(t0, t2), u3 = vec_sub(t1, t3);
    const vec_f u6 = difference_of(b4, b6), u7 = difference_of(b5, b7);

    o[0] = vec_add(t0, t2);
    o[7] = negate(vec_add(t1, t3));
    o[1] = negate(sum_of(b4, b6));
    o[6] = sum_of(b5, b7);
    o[3] = negate(scale(vec_add(u2, u3), 11585));
    o[4] = scale(vec_sub(u2, u3), 11585);
    o[2] = scale(vec_add(u6, u7), 11585);
    o[5] = negate(scale(vec_sub(u6, u7), 11585));
}

static av_always_inline void iadst16(vec_f *o, Inputs n)
{
    const Sum s0  = in_products(n, 15, 16364,  0,    804, 1), s8  = in_products(n, 7, 11003,  8,  12140, 0);
    const Sum s1  = in_products(n, 15,   804,  0, -16364, 1), s9  = in_products(n, 7, 12140,  8, -11003, 0);
    const Sum s2  = in_products(n, 13, 15893,  2,   3981, 1), s10 = in_products(n, 5,  8423, 10,  14053, 0);
    const Sum s3  = in_products(n, 13,  3981,  2, -15893, 1), s11 = in_products(n, 5, 14053, 10,  -8423, 0);
    const Sum s4  = in_products(n, 11, 14811,  4,   7005, 1), s12 = in_products(n, 3,  5520, 12,  15426, 0);
    const Sum s5  = in_products(n, 11,  7005,  4, -14811, 1), s13 = in_products(n, 3, 15426, 12,  -5520, 0);
    const Sum s6  = in_products(n,  9, 13160,  6,   9760, 1), s14 = in_products(n, 1,  2404, 14,  16207, 0);
    const Sum s7  = in_products(n,  9,  9760,  6, -13160, 1), s15 = in_products(n, 1, 16207, 14,  -2404, 0);
    const vec_f a0 = sum_of(s0, s8),  a8  = difference_of(s0, s8);
    const vec_f a1 = sum_of(s1, s9),  a9  = difference_of(s1, s9);
    const vec_f a2 = sum_of(s2, s10), a10 = difference_of(s2, s10);
    const vec_f a3 = sum_of(s3, s11), a11 = difference_of(s3, s11);
    const vec_f a4 = sum_of(s4, s12), a12 = difference_of(s4, s12);
    const vec_f a5 = sum_of(s5, s13), a13 = difference_of(s5, s13);
    const vec_f a6 = sum_of(s6, s14), a14 = difference_of(s6, s14);
    const vec_f a7 = sum_of(s7, s15), a15 = difference_of(s7, s15);
    const Sum p8  = products(a8,  16069, a9,    3196, 1), p12 = products(a13, 16069, a12,  -3196, 0);
    const Sum p9  = products(a8,   3196, a9,  -16069, 1), p13 = products(a13,  3196, a12,  16069, 0);
    const Sum p10 = products(a10,  9102, a11,  13623, 1), p14 = products(a15,  9102, a14, -13623, 0);
    const Sum p11 = products(a10, 13623, a11,  -9102, 1), p15 = products(a15, 13623, a14,   9102, 0);
    const vec_f t0 = vec_add(a0, a4), t4 = vec_sub(a0, a4);
    const vec_f t1 = vec_add(a1, a5), t5 = vec_sub(a1, a5);
    const vec_f t2 = vec_add(a2, a6), t6 = vec_sub(a2, a6);
    const vec_f t3 = vec_add(a3, a7), t7 = vec_sub(a3, a7);
    const vec_f b8  = sum_of(p8, p12),  b12 = difference_of(p8, p12);
    const vec_f b9  = sum_of(p9, p13),  b13 = difference_of(p9, p13);
    const vec_f b10 = sum_of(p10, p14), b14 = difference_of(p10, p14);
    const vec_f b11 = sum_of(p11, p15), b15 = difference_of(p11, p15);
    const Sum q4  = products(t4,  15137, t5,    6270, 1), q6  = products(t7,  15137, t6,  -6270, 0);
    const Sum q5  = products(t4,   6270, t5,  -15137, 1), q7  = products(t7,   6270, t6,  15137, 0);
    const Sum q12 = products(b12, 15137, b13,   6270, 1), q14 = products(b15, 15137, b14, -6270, 0);
    const Sum q13 = products(b12,  6270, b13, -15137, 1), q15 = products(b15,  6270, b14, 15137, 0);
    const vec_f c2  = vec_sub(t0, t2),   c3  = vec_sub(t1, t3);
    const vec_f c6  = difference_of(q4, q6), c7 = difference_of(q5, q7);
    const vec_f c10 = vec_sub(b8, b10),  c11 = vec_sub(b9, b11);
    const vec_f c14 = difference_of(q12, q14), c15 = difference_of(q13, q15);

    o[ 0] = vec_add(t0, t2);
    o[15] = negate(vec_add(t1, t3));
    o[ 3] = negate(sum_of(q4, q6));
    o[12] = sum_of(q5, q7);
    o[ 1] = negate(vec_add(b8, b10));
    o[14] = vec_add(b9, b11);
    o[ 2] = sum_of(q12, q14);
    o[13] = negate(sum_of(q13, q15));
    o[ 7] = scale(vec_add(c2, c3), -11585);
    o[ 8] = scale(vec_sub(c2, c3), 11585);
    o[ 4] = scale(vec_add(c7, c6), 11585);
    o[11] = scale(vec_sub(c7, c6), 11585);
    o[ 6] = scale(vec_add(c11, c10), 11585);
    o[ 9] = scale(vec_sub(c11, c10), 11585);
    o[ 5] = scale(vec_add(c14, c15), -11585);
    o[10] = scale(vec_sub(c14, c15), 11585);
}

/* One dimension of sz, 4 columns at once; only the first nz inputs count. */
typedef void (*transform_fn)(vec_f *out, const vec_f *in);

#define TRANSFORM(name, sz, nz)                                                                            \
static av_noinline void name##sz##_##nz(vec_f *out, const vec_f *in)                                       \
{                                                                                                          \
    vec_f o[sz];                                                                                           \
    name##sz(o, (Inputs) { in, 1, nz });                                                                   \
    _Pragma("GCC unroll 32")                                                                               \
    for (int i = 0; i < sz; i++)                                                                           \
        vec_st(o[i], 16 * i, (float *)out);                                                                \
}
TRANSFORM(idct, 4, 4)
TRANSFORM(idct, 8, 4)
TRANSFORM(idct, 8, 8)
TRANSFORM(idct, 16, 4)
TRANSFORM(idct, 16, 8)
TRANSFORM(idct, 16, 16)
TRANSFORM(idct, 32, 4)
TRANSFORM(idct, 32, 8)
TRANSFORM(idct, 32, 16)
TRANSFORM(idct, 32, 32)
TRANSFORM(iadst, 4, 4)
TRANSFORM(iadst, 8, 4)
TRANSFORM(iadst, 8, 8)
TRANSFORM(iadst, 16, 4)
TRANSFORM(iadst, 16, 8)
TRANSFORM(iadst, 16, 16)

static av_always_inline void transpose4(vec_f *d, vec_f a, vec_f b, vec_f c, vec_f e)
{
    const vec_f ach = vec_mergeh(a, c), acl = vec_mergel(a, c);
    const vec_f beh = vec_mergeh(b, e), bel = vec_mergel(b, e);
    d[0] = vec_mergeh(ach, beh);
    d[1] = vec_mergel(ach, beh);
    d[2] = vec_mergeh(acl, bel);
    d[3] = vec_mergel(acl, bel);
}

static av_always_inline vec_s16 clip_10(vec_s16 v)
{
    const vec_s16 max = (vec_s16)vec_sr((vec_u16)vec_splat_s16(-1), vec_splat_u16(6));
    return vec_min(vec_max(v, vec_splat_s16(0)), max);
}

/* A block of which only the first nz rows and columns may not be zero. */
static av_always_inline void itxfm_add(uint8_t *dst, ptrdiff_t stride, int16_t *block, const int sz, const int bits,
                                       transform_fn first, transform_fn second, int nz, const int high)
{
    vec_f t[8][32], v[2][32];
    vec_s16 res[2][32];
    const int groups = sz / 4;
    const vec_s16 round = vec_sl(vec_splat_s16(1), vec_splat_u16(bits - 1));

    for (int g = 0; g < nz / 4; g++) {
        for (int i = 0; i < nz; i++) {
            const int at = i * sz + g * 4;
            vec_s32 w;
            if (high) {
                w = vec_ld(at * 4, (const int32_t *)block);
            } else {
                const vec_s16 s = vec_ld(at * 2, block);
                w = at & 4 ? vec_unpackl(s) : vec_unpackh(s);
            }
            v[0][i] = vec_ctf(w, 0);
        }
        first(v[0], v[0]);
        for (int h = 0; h < groups; h++)
            transpose4(&t[h][g * 4], v[0][h * 4], v[0][h * 4 + 1], v[0][h * 4 + 2], v[0][h * 4 + 3]);
    }

    for (int i = 0; i < nz * sz * (high ? 4 : 2); i += 16)
        vec_st(vec_splat_s16(0), i, block);

    for (int h = 0; h < groups; h += 2) {
        second(v[0], t[h]);
        if (groups > 1)
            second(v[1], t[h + 1]);
#pragma GCC unroll 4
        for (int i = 0; i < sz; i++) {
            vec_s32 a = vec_cts(v[0][i], 0), b = groups > 1 ? vec_cts(v[1][i], 0) : a;
            vec_s16 r;
            if (high) {
                const vec_s32 round32 = vec_sl(vec_splat_s32(1), vec_splat_u32(bits - 1));
                a = vec_sra(vec_add(a, round32), vec_splat_u32(bits));
                b = vec_sra(vec_add(b, round32), vec_splat_u32(bits));
                r = vec_packs(a, b);
            } else {
                r = vec_sra(vec_adds(vec_packs(a, b), round), vec_splat_u16(bits));
            }
            if (high) {
                uint8_t *const p = dst + i * stride + h * 8;
                store(p, (vec_u8)clip_10(vec_adds(vec_ld(0, (const int16_t *)p), r)), sz == 4 ? 8 : 16);
            } else if (sz <= 8) {
                uint8_t *const p = dst + i * stride;
                const vec_s16 d = (vec_s16)vec_perm(vec_ld(0, p), vec_splat_u8(0), widener(p));
                const vec_s16 x = vec_adds(d, r);
                store(p, vec_packsu(x, x), sz);
            } else {
                res[h / 2 & 1][i] = r;
            }
        }
        if (!high && sz > 8 && (h & 2)) {
            uint8_t *p = dst + (h - 2) * 4;
#pragma GCC unroll 4
            for (int i = 0; i < sz; i++) {
                const vec_u8 d = vec_ld(0, p);
                vec_st(vec_packsu(vec_adds(wide_h(d), res[0][i]), vec_adds(wide_l(d), res[1][i])), 0, p);
                p += stride;
            }
        }
    }
}

/* The first coefficient alone. */
static av_always_inline void dc_add(uint8_t *dst, ptrdiff_t stride, int16_t *block, int sz, int bits, const int high)
{
    const int64_t dc = high ? *(int32_t *)block : *block;
    const int t = (((dc * 11585 + (1 << 13)) >> 14) * 11585 + (1 << 13)) >> 14;
    const int bytes = sz << high;
    DECLARE_ALIGNED(16, int16_t, r)[8];
    vec_s16 v;

    if (high)
        *(int32_t *)block = 0;
    else
        *block = 0;
    r[0] = (int)(t + (1U << (bits - 1))) >> bits;
    v = (vec_s16)SPLAT_HALF(vec_ld(0, r), 0);
    if (high) {
        for (int y = 0; y < sz; y++) {
#pragma GCC unroll 4
            for (int x = 0; x < bytes; x += 16)
                store(dst + x, (vec_u8)clip_10(vec_adds(vec_ld(x, (const int16_t *)dst), v)), FFMIN(bytes, 16));
            dst += stride;
        }
    } else {
        const vec_s16 minus = vec_subs(vec_splat_s16(0), v);
        const vec_u8 up = vec_packsu(v, v), down = vec_packsu(minus, minus);
        for (int y = 0; y < sz; y++) {
#pragma GCC unroll 2
            for (int x = 0; x < bytes; x += 16)
                if (sz == 4)
                    vec_ste((vec_u32)vec_subs(vec_adds(vec_ld(0, dst), up), down), 0, (uint32_t *)dst);
                else
                    store(dst + x, vec_subs(vec_adds(vec_ld(x, dst), up), down), FFMIN(bytes, 16));
            dst += stride;
        }
    }
}

/* [log2(size) - 2][type][0: 4, 1: 8, 2: 16 rows and columns]: how many of the
 * first coefficients in scan order those rows and columns hold. */
static int16_t held[4][4][3];

static av_cold void count_held(void)
{
    for (int tx = 0; tx < 4; tx++)
        for (int type = 0; type < 4; type++)
            for (int k = 0; k < 3; k++) {
                const int16_t *scan = ff_vp9_scans[tx][type];
                const int sz = 4 << tx, nz = 4 << k;
                int n = 0;
                while (n < sz * sz && scan[n] % sz < nz && scan[n] / sz < nz)
                    n++;
                held[tx][type][k] = n;
            }
}

#define ITX_SIZE(sz, bits, high)                                                                           \
static av_noinline void add_##sz##_##high(uint8_t *dst, ptrdiff_t stride, int16_t *block,                  \
                                          transform_fn first, transform_fn second, int nz)                 \
{                                                                                                          \
    itxfm_add(dst, stride, block, sz, bits, first, second, nz, high);                                      \
}                                                                                                          \
static av_noinline void dc_##sz##_##high(uint8_t *dst, ptrdiff_t stride, int16_t *block)                   \
{                                                                                                          \
    dc_add(dst, stride, block, sz, bits, high);                                                            \
}
#define ITX_SIZES(high)                                                                                    \
ITX_SIZE(4, 4, high) ITX_SIZE(8, 5, high) ITX_SIZE(16, 6, high) ITX_SIZE(32, 6, high)
ITX_SIZES(0)
ITX_SIZES(1)

#define ITX_TYPE(name, type, a, b, high)                                                                   \
static void name##4_add_##high(uint8_t *dst, ptrdiff_t stride, int16_t *block, int eob)                    \
{                                                                                                          \
    if (type == DCT_DCT && eob == 1)                                                                       \
        dc_4_##high(dst, stride, block);                                                                   \
    else                                                                                                   \
        add_4_##high(dst, stride, block, a##4_4, b##4_4, 4);                                               \
}                                                                                                          \
static void name##8_add_##high(uint8_t *dst, ptrdiff_t stride, int16_t *block, int eob)                    \
{                                                                                                          \
    if (type == DCT_DCT && eob == 1)                                                                       \
        dc_8_##high(dst, stride, block);                                                                   \
    else if (eob <= held[1][type][0])                                                                      \
        add_8_##high(dst, stride, block, a##8_4, b##8_4, 4);                                               \
    else                                                                                                   \
        add_8_##high(dst, stride, block, a##8_8, b##8_8, 8);                                               \
}                                                                                                          \
static void name##16_add_##high(uint8_t *dst, ptrdiff_t stride, int16_t *block, int eob)                   \
{                                                                                                          \
    if (type == DCT_DCT && eob == 1)                                                                       \
        dc_16_##high(dst, stride, block);                                                                  \
    else if (eob <= held[2][type][0])                                                                      \
        add_16_##high(dst, stride, block, a##16_4, b##16_4, 4);                                            \
    else if (eob <= held[2][type][1])                                                                      \
        add_16_##high(dst, stride, block, a##16_8, b##16_8, 8);                                            \
    else                                                                                                   \
        add_16_##high(dst, stride, block, a##16_16, b##16_16, 16);                                         \
}
#define ITX_TYPES(high)                                                                                    \
ITX_TYPE(dct_dct,   DCT_DCT,   idct,  idct,  high)                                                         \
ITX_TYPE(adst_dct,  DCT_ADST,  iadst, idct,  high)                                                         \
ITX_TYPE(dct_adst,  ADST_DCT,  idct,  iadst, high)                                                         \
ITX_TYPE(adst_adst, ADST_ADST, iadst, iadst, high)                                                         \
static void dct_dct32_add_##high(uint8_t *dst, ptrdiff_t stride, int16_t *block, int eob)                  \
{                                                                                                          \
    if (eob == 1)                                                                                          \
        dc_32_##high(dst, stride, block);                                                                  \
    else if (eob <= held[3][DCT_DCT][0])                                                                   \
        add_32_##high(dst, stride, block, idct32_4, idct32_4, 4);                                          \
    else if (eob <= held[3][DCT_DCT][1])                                                                   \
        add_32_##high(dst, stride, block, idct32_8, idct32_8, 8);                                          \
    else if (eob <= held[3][DCT_DCT][2])                                                                   \
        add_32_##high(dst, stride, block, idct32_16, idct32_16, 16);                                       \
    else                                                                                                   \
        add_32_##high(dst, stride, block, idct32_32, idct32_32, 32);                                       \
}
ITX_TYPES(0)
ITX_TYPES(1)

#define ITX_SET1(tx, sz, high)                                                                             \
    dsp->itxfm_add[tx][DCT_DCT]   = dct_dct##sz##_add_##high;                                              \
    dsp->itxfm_add[tx][DCT_ADST]  = adst_dct##sz##_add_##high;                                             \
    dsp->itxfm_add[tx][ADST_DCT]  = dct_adst##sz##_add_##high;                                             \
    dsp->itxfm_add[tx][ADST_ADST] = adst_adst##sz##_add_##high;
#define ITX_SET(high)                                                                                      \
    ITX_SET1(TX_4X4, 4, high) ITX_SET1(TX_8X8, 8, high) ITX_SET1(TX_16X16, 16, high)                       \
    for (int i = 0; i < N_TXFM_TYPES; i++)                                                                 \
        dsp->itxfm_add[TX_32X32][i] = dct_dct32_add_##high;

/* The loop filters, of 8-bit pixels, 16 along the edge at a time. */

static av_always_inline vec_u8 distance(vec_u8 a, vec_u8 b)
{
    return vec_or(vec_subs(a, b), vec_subs(b, a));
}

/* The mask of the pixels where a <= b. */
static av_always_inline vec_u8 at_most(vec_u8 a, vec_u8 b)
{
    return (vec_u8)vec_cmpeq(vec_subs(a, b), vec_splat_u8(0));
}

static av_always_inline int none(vec_u8 mask)
{
    return vec_all_eq(mask, vec_splat_u8(0));
}

/* The sum for the next pixel of one of the flat filters, which has as many
 * pixels of w on either side as reach, the last ones standing in for more. */
static av_always_inline vec_u16 next_sum(vec_u16 sum, const vec_u16 *w, int i, int reach, int last)
{
    return vec_add(vec_sub(sum, vec_add(w[FFMAX(i - reach, 0)], w[i])),
                   vec_add(w[i + 1], w[FFMIN(i + reach + 1, last)]));
}

static av_always_inline vec_u16 first_sum8(const vec_u16 *w)
{
    return vec_add(vec_add(vec_add(vec_sl(vec_add(w[0], w[1]), vec_splat_u16(1)), w[0]), vec_add(w[2], w[3])),
                   vec_add(w[4], vec_splat_u16(4)));
}

static av_always_inline vec_u16 first_sum16(const vec_u16 *w)
{
    return vec_add(vec_add(vec_add(vec_sub(vec_sl(w[0], vec_splat_u16(3)), w[0]), vec_add(w[1], w[1])),
                           vec_add(vec_add(w[2], w[3]), vec_add(w[4], w[5]))),
                   vec_add(vec_add(w[6], w[7]), vec_add(w[8], vec_splat_u16(8))));
}

/* The pixels across the edge, v[8 - wide / 2] to v[7 + wide / 2] (v[4] to v[11]
 * for 4), of which those in the mask valid are filtered, with the 8 pixel filter
 * where wide8 says so. How many on either side may have changed: 0, 2, 3 or 7. */
static av_always_inline int filter_edge(vec_u8 v[16], vec_u8 E, vec_u8 I, vec_u8 H,
                                        vec_u8 valid, vec_u8 wide8, const int wide)
{
    const vec_u8 one = vec_splat_u8(1), sign = vec_sl(vec_splat_u8(-1), vec_splat_u8(7));
    const vec_u8 p3 = v[4], p2 = v[5], p1 = v[6], p0 = v[7], q0 = v[8], q1 = v[9], q2 = v[10], q3 = v[11];
    const vec_u8 near = vec_max(distance(p1, p0), distance(q1, q0));
    const vec_u8 step = distance(p0, q0);
    vec_u8 most, fm, hev, flat = vec_splat_u8(0), flat16 = flat;

    most = vec_max(vec_max(distance(p3, p2), distance(p2, p1)), vec_max(distance(q3, q2), distance(q2, q1)));
    most = vec_max(most, near);
    fm   = vec_and(at_most(most, I), at_most(vec_adds(vec_adds(step, step), vec_sr(distance(p1, q1), one)), E));
    fm   = vec_and(fm, valid);
    if (none(fm))
        return 0;
    hev = (vec_u8)vec_cmpgt(near, H);

    if (wide >= 8) {
        most = vec_max(vec_max(distance(p3, p0), distance(p2, p0)), vec_max(distance(q3, q0), distance(q2, q0)));
        flat = vec_and(vec_and(at_most(vec_max(most, near), one), fm), wide8);
    }

    {
        const vec_s8 ps1 = (vec_s8)vec_xor(p1, sign), ps0 = (vec_s8)vec_xor(p0, sign);
        const vec_s8 qs0 = (vec_s8)vec_xor(q0, sign), qs1 = (vec_s8)vec_xor(q1, sign);
        const vec_s8 d = vec_subs(qs0, ps0);
        const vec_u8 three = vec_splat_u8(3);
        vec_s8 f = vec_and(vec_subs(ps1, qs1), (vec_s8)hev), f1, f2;
        f  = vec_adds(vec_adds(vec_adds(f, d), d), d);
        f  = vec_and(f, (vec_s8)vec_andc(fm, flat));
        f1 = vec_sra(vec_adds(f, vec_splat_s8(4)), three);
        f2 = vec_sra(vec_adds(f, vec_splat_s8(3)), three);
        v[7] = vec_xor((vec_u8)vec_adds(ps0, f2), sign);
        v[8] = vec_xor((vec_u8)vec_subs(qs0, f1), sign);
        f  = vec_andc(vec_sra(vec_add(f1, (vec_s8)one), one), (vec_s8)hev);
        v[6] = vec_xor((vec_u8)vec_adds(ps1, f), sign);
        v[9] = vec_xor((vec_u8)vec_subs(qs1, f), sign);
    }

    if (wide < 8 || none(flat))
        return 2;

    if (wide == 16) {
        most = vec_max(vec_max(vec_max(distance(v[0], p0), distance(v[1], p0)),
                               vec_max(distance(v[2], p0), distance(v[3], p0))),
                       vec_max(vec_max(distance(v[12], q0), distance(v[13], q0)),
                               vec_max(distance(v[14], q0), distance(v[15], q0))));
        flat16 = vec_and(at_most(most, one), flat);
    }

    if (wide < 16 || !vec_all_eq(flat, flat16)) {
        const vec_u16 three = vec_splat_u16(3);
        const vec_u8 p[8] = { p3, p2, p1, p0, q0, q1, q2, q3 };
        vec_u16 wh[8], wl[8], sh, sl;
#pragma GCC unroll 8
        for (int i = 0; i < 8; i++) {
            wh[i] = (vec_u16)wide_h(p[i]);
            wl[i] = (vec_u16)wide_l(p[i]);
        }
        sh = first_sum8(wh);
        sl = first_sum8(wl);
#pragma GCC unroll 6
        for (int i = 1; i < 7; i++) {
            v[4 + i] = vec_sel(v[4 + i], vec_packsu(vec_sr(sh, three), vec_sr(sl, three)), flat);
            if (i < 6) {
                sh = next_sum(sh, wh, i, 3, 7);
                sl = next_sum(sl, wl, i, 3, 7);
            }
        }
    }

    if (wide < 16 || none(flat16))
        return 3;

    {
        const vec_u16 four = vec_splat_u16(4);
        const vec_u8 p[16] = { v[0], v[1], v[2], v[3], p3, p2, p1, p0, q0, q1, q2, q3, v[12], v[13], v[14], v[15] };
        vec_u16 wh[16], wl[16], sh, sl;
#pragma GCC unroll 16
        for (int i = 0; i < 16; i++) {
            wh[i] = (vec_u16)wide_h(p[i]);
            wl[i] = (vec_u16)wide_l(p[i]);
        }
        sh = first_sum16(wh);
        sl = first_sum16(wl);
#pragma GCC unroll 14
        for (int i = 1; i < 15; i++) {
            v[i] = vec_sel(v[i], vec_packsu(vec_sr(sh, four), vec_sr(sl, four)), flat16);
            if (i < 14) {
                sh = next_sum(sh, wh, i, 7, 15);
                sl = next_sum(sl, wl, i, 7, 15);
            }
        }
    }
    return 7;
}

/* An edge between rows, n pixels (8 or 16) of it. */
static av_always_inline void lf_v(uint8_t *dst, ptrdiff_t stride, vec_u8 E, vec_u8 I, vec_u8 H,
                                  vec_u8 valid, vec_u8 wide8, const int wide, const int n)
{
    const int side = wide == 16 ? 8 : 4;
    vec_u8 v[16];
    int changed;

#pragma GCC unroll 16
    for (int i = -side; i < side; i++)
        v[8 + i] = n == 16 ? vec_ld(0, dst + i * stride) : load(dst + i * stride, 8);
    changed = filter_edge(v, E, I, H, valid, wide8, wide);
#pragma GCC unroll 8
    for (int i = 0; i < (wide == 16 ? 7 : wide == 8 ? 3 : 2); i++) {
        if (i == 0 || i == 2 || i == 3)
            if (changed <= i)
                return;
        if (n == 8) {
            v[7 - i] = vec_sld(vec_sld(v[7 - i], v[7 - i], 8), v[7 - i], 8);
            v[8 + i] = vec_sld(vec_sld(v[8 + i], v[8 + i], 8), v[8 + i], 8);
        }
        store(dst - (i + 1) * stride, v[7 - i], n);
        store(dst + i * stride, v[8 + i], n);
    }
}

/* Steps of the merges that make columns of n rows: log2(16) of them for all. */
static av_always_inline void merges(vec_u8 *v, int n, int steps)
{
#pragma GCC unroll 4
    for (int s = 0; s < steps; s++) {
        vec_u8 t[16];
#pragma GCC unroll 8
        for (int i = 0; i < n / 2; i++) {
            t[2 * i]     = vec_mergeh(v[i], v[i + n / 2]);
            t[2 * i + 1] = vec_mergel(v[i], v[i + n / 2]);
        }
#pragma GCC unroll 16
        for (int i = 0; i < n; i++)
            v[i] = t[i];
    }
}

/* An edge between columns, 8 or 16 rows of it. */
static av_always_inline void lf_h(uint8_t *dst, ptrdiff_t stride, vec_u8 E, vec_u8 I, vec_u8 H,
                                  vec_u8 valid, vec_u8 wide8, const int wide, const int rows)
{
    vec_u8 v[16], r[8];
    int changed;

    if (wide == 16) {
#pragma GCC unroll 16
        for (int i = 0; i < 16; i++)
            v[i] = i < rows ? load(dst - 8 + i * stride, 16) : vec_splat_u8(0);
        merges(v, 16, 4);
    } else {
#pragma GCC unroll 8
        for (int i = 0; i < 8; i++) {
            const vec_u8 a = load(dst - 4 + i * stride, 8);
            r[i] = vec_mergeh(a, rows == 16 ? load(dst - 4 + (i + 8) * stride, 8) : vec_splat_u8(0));
        }
        merges(r, 8, 3);
#pragma GCC unroll 8
        for (int i = 0; i < 8; i++)
            v[4 + i] = r[i];
    }

    changed = filter_edge(v, E, I, H, valid, wide8, wide);
    if (!changed)
        return;
    if (wide == 16 && changed == 7) {
        merges(v, 16, 4);
        for (int i = 0; i < rows; i++) {
            uint32_t *const p = (uint32_t *)(dst - 8);
            vec_u32 w = (vec_u32)v[i];
            if ((uintptr_t)p & 8)
                w = vec_sld(w, w, 8);
            vec_ste(w, 0, p);
            vec_ste(w, 4, p);
            vec_ste(w, 8, p);
            vec_ste(w, 12, p);
            dst += stride;
        }
        return;
    }
#pragma GCC unroll 8
    for (int i = 0; i < 8; i++)
        r[i] = v[4 + i];
    merges(r, 8, 3);
#pragma GCC unroll 8
    for (int i = 0; i < rows; i += 2) {
        uint32_t *const p = (uint32_t *)(dst - 4), *const q = (uint32_t *)(dst - 4 + stride);
        const vec_u8 w = r[i / 2];
        vec_ste(SPLAT_WORD(w, 0), 0, p);
        vec_ste(SPLAT_WORD(w, 1), 4, p);
        vec_ste(SPLAT_WORD(w, 2), 0, q);
        vec_ste(SPLAT_WORD(w, 3), 4, q);
        dst += 2 * stride;
    }
}

#define ALL         ((vec_u8)vec_splat_s8(-1))
#define FIRST_HALF  vec_sld(ALL, vec_splat_u8(0), 8)
#define SECOND_HALF vec_sld(vec_splat_u8(0), ALL, 8)
/* The low byte of a number in the first 8, the next one in the others. */
#define PAIR(x)     vec_sld(splat_byte((x) & 0xff), splat_byte((x) >> 8), 8)

#define LF_8(wide)                                                                                         \
static void loop_filter_v_##wide##_8_vmx128(uint8_t *dst, ptrdiff_t stride, int E, int I, int H)           \
{                                                                                                          \
    lf_v(dst, stride, splat_byte(E), splat_byte(I), splat_byte(H), FIRST_HALF, ALL, wide, 8);              \
}                                                                                                          \
static void loop_filter_h_##wide##_8_vmx128(uint8_t *dst, ptrdiff_t stride, int E, int I, int H)           \
{                                                                                                          \
    lf_h(dst, stride, splat_byte(E), splat_byte(I), splat_byte(H), FIRST_HALF, ALL, wide, 8);              \
}
LF_8(4)
LF_8(8)
LF_8(16)

static void loop_filter_v_16_16_vmx128(uint8_t *dst, ptrdiff_t stride, int E, int I, int H)
{
    lf_v(dst, stride, splat_byte(E), splat_byte(I), splat_byte(H), ALL, ALL, 16, 16);
}

static void loop_filter_h_16_16_vmx128(uint8_t *dst, ptrdiff_t stride, int E, int I, int H)
{
    lf_h(dst, stride, splat_byte(E), splat_byte(I), splat_byte(H), ALL, ALL, 16, 16);
}

#define LF_MIX(a, b, wide, mask)                                                                           \
static void loop_filter_v_##a##b##_16_vmx128(uint8_t *dst, ptrdiff_t stride, int E, int I, int H)          \
{                                                                                                          \
    lf_v(dst, stride, PAIR(E), PAIR(I), PAIR(H), ALL, mask, wide, 16);                                     \
}                                                                                                          \
static void loop_filter_h_##a##b##_16_vmx128(uint8_t *dst, ptrdiff_t stride, int E, int I, int H)          \
{                                                                                                          \
    lf_h(dst, stride, PAIR(E), PAIR(I), PAIR(H), ALL, mask, wide, 16);                                     \
}
LF_MIX(4, 4, 4, ALL)
LF_MIX(4, 8, 8, SECOND_HALF)
LF_MIX(8, 4, 8, FIRST_HALF)
LF_MIX(8, 8, 8, ALL)

/* Intra prediction: the modes whose rows or columns are alike, and TrueMotion. */

static av_always_inline void fill(uint8_t *dst, ptrdiff_t stride, vec_u8 a, vec_u8 b, int sz)
{
    for (int y = 0; y < sz; y++) {
        vec_st(a, 0, dst);
        if (sz == 32)
            vec_st(b, 16, dst);
        dst += stride;
    }
}

static av_always_inline int sum_bytes(const uint8_t *p, int n)
{
    int sum = 0;
    for (int i = 0; i < n; i++)
        sum += p[i];
    return sum;
}

#define INTRA(sz, log)                                                                                     \
static void vert_##sz##_vmx128(uint8_t *dst, ptrdiff_t stride, const uint8_t *left, const uint8_t *top)    \
{                                                                                                          \
    const vec_u8 a = load(top, 16);                                                                        \
    fill(dst, stride, a, sz == 32 ? load(top + 16, 16) : a, sz);                                           \
}                                                                                                          \
static void hor_##sz##_vmx128(uint8_t *dst, ptrdiff_t stride, const uint8_t *left, const uint8_t *top)     \
{                                                                                                          \
    for (int y = 0; y < sz; y++) {                                                                         \
        const vec_u8 a = splat_byte(left[sz - 1 - y]);                                                     \
        fill(dst, stride, a, a, 1);                                                                        \
        if (sz == 32)                                                                                      \
            vec_st(a, 16, dst);                                                                            \
        dst += stride;                                                                                     \
    }                                                                                                      \
}                                                                                                          \
static void dc_##sz##_vmx128(uint8_t *dst, ptrdiff_t stride, const uint8_t *left, const uint8_t *top)      \
{                                                                                                          \
    const vec_u8 v = splat_byte((sum_bytes(left, sz) + sum_bytes(top, sz) + sz) >> (log + 1));             \
    fill(dst, stride, v, v, sz);                                                                           \
}                                                                                                          \
static void dc_left_##sz##_vmx128(uint8_t *dst, ptrdiff_t stride, const uint8_t *left, const uint8_t *top) \
{                                                                                                          \
    const vec_u8 v = splat_byte((sum_bytes(left, sz) + sz / 2) >> log);                                    \
    fill(dst, stride, v, v, sz);                                                                           \
}                                                                                                          \
static void dc_top_##sz##_vmx128(uint8_t *dst, ptrdiff_t stride, const uint8_t *left, const uint8_t *top)  \
{                                                                                                          \
    const vec_u8 v = splat_byte((sum_bytes(top, sz) + sz / 2) >> log);                                     \
    fill(dst, stride, v, v, sz);                                                                           \
}
INTRA(16, 4)
INTRA(32, 5)

/* A row is top plus what its left pixel is above the corner, or less what it is below. */
#define INTRA_TM(sz)                                                                                       \
static void tm_##sz##_vmx128(uint8_t *dst, ptrdiff_t stride, const uint8_t *left, const uint8_t *top)      \
{                                                                                                          \
    const vec_u8 corner = splat_byte(top[-1]);                                                             \
    const int n = FFMIN(sz, 16);                                                                           \
    vec_u8 a = load(top, n), b = sz == 32 ? load(top + 16, 16) : a;                                        \
    if (sz == 8)                                                                                           \
        a = vec_sld(vec_sld(a, a, 8), a, 8);                                                               \
    for (int y = 0; y < sz; y++) {                                                                         \
        const vec_u8 l = splat_byte(left[sz - 1 - y]);                                                     \
        const vec_u8 up = vec_subs(l, corner), down = vec_subs(corner, l);                                 \
        store(dst, vec_subs(vec_adds(a, up), down), n);                                                    \
        if (sz == 32)                                                                                      \
            vec_st(vec_subs(vec_adds(b, up), down), 16, dst);                                              \
        dst += stride;                                                                                     \
    }                                                                                                      \
}
INTRA_TM(4)
INTRA_TM(8)
INTRA_TM(16)
INTRA_TM(32)

static av_cold void init_8(VP9DSPContext *dsp)
{
    COPY_SET(0, 0, copy64_0) COPY_SET(1, 0, copy32_0) COPY_SET(2, 0, copy16_0) COPY_SET(3, 0, copy8_0)
    COPY_SET(0, 1, avg64_0)  COPY_SET(1, 1, avg32_0)  COPY_SET(2, 1, avg16_0)  COPY_SET(3, 1, avg8_0)
    ITX_SET(0)

    dsp->loop_filter_8[0][0] = loop_filter_h_4_8_vmx128;
    dsp->loop_filter_8[0][1] = loop_filter_v_4_8_vmx128;
    dsp->loop_filter_8[1][0] = loop_filter_h_8_8_vmx128;
    dsp->loop_filter_8[1][1] = loop_filter_v_8_8_vmx128;
    dsp->loop_filter_8[2][0] = loop_filter_h_16_8_vmx128;
    dsp->loop_filter_8[2][1] = loop_filter_v_16_8_vmx128;
    dsp->loop_filter_16[0] = loop_filter_h_16_16_vmx128;
    dsp->loop_filter_16[1] = loop_filter_v_16_16_vmx128;
    dsp->loop_filter_mix2[0][0][0] = loop_filter_h_44_16_vmx128;
    dsp->loop_filter_mix2[0][0][1] = loop_filter_v_44_16_vmx128;
    dsp->loop_filter_mix2[0][1][0] = loop_filter_h_48_16_vmx128;
    dsp->loop_filter_mix2[0][1][1] = loop_filter_v_48_16_vmx128;
    dsp->loop_filter_mix2[1][0][0] = loop_filter_h_84_16_vmx128;
    dsp->loop_filter_mix2[1][0][1] = loop_filter_v_84_16_vmx128;
    dsp->loop_filter_mix2[1][1][0] = loop_filter_h_88_16_vmx128;
    dsp->loop_filter_mix2[1][1][1] = loop_filter_v_88_16_vmx128;

#define INTRA_SET(tx, sz)                                                                                  \
    dsp->intra_pred[tx][VERT_PRED]    = vert_##sz##_vmx128;                                                \
    dsp->intra_pred[tx][HOR_PRED]     = hor_##sz##_vmx128;                                                 \
    dsp->intra_pred[tx][DC_PRED]      = dc_##sz##_vmx128;                                                  \
    dsp->intra_pred[tx][LEFT_DC_PRED] = dc_left_##sz##_vmx128;                                             \
    dsp->intra_pred[tx][TOP_DC_PRED]  = dc_top_##sz##_vmx128;
    INTRA_SET(TX_16X16, 16)
    INTRA_SET(TX_32X32, 32)
    dsp->intra_pred[TX_4X4][TM_VP8_PRED]   = tm_4_vmx128;
    dsp->intra_pred[TX_8X8][TM_VP8_PRED]   = tm_8_vmx128;
    dsp->intra_pred[TX_16X16][TM_VP8_PRED] = tm_16_vmx128;
    dsp->intra_pred[TX_32X32][TM_VP8_PRED] = tm_32_vmx128;
}

static av_cold void init_10(VP9DSPContext *dsp)
{
    COPY_SET(0, 0, copy128_0) COPY_SET(1, 0, copy64_0) COPY_SET(2, 0, copy32_0) COPY_SET(3, 0, copy16_0)
    COPY_SET(4, 0, copy8_0)
    COPY_SET(0, 1, avg128_1) COPY_SET(1, 1, avg64_1) COPY_SET(2, 1, avg32_1) COPY_SET(3, 1, avg16_1)
    COPY_SET(4, 1, avg8_1)
    ITX_SET(1)
}

av_cold void ff_vp9dsp_init_vmx128(VP9DSPContext *dsp, int bpp)
{
    if (bpp > 10)
        return;

    /* The same numbers whichever thread writes them. */
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 16; j++)
            for (int k = 0; k < 8; k++)
                filters[i][j][k] = ff_vp9_subpel_filters[i][j][k] / 128.0f;
    count_held();

    if (bpp == 8) {
        MC_SET(0, put, 8)
        MC_SET(1, avg, 8)
        init_8(dsp);
    } else {
        MC_SET(0, put, 10)
        MC_SET(1, avg, 10)
        init_10(dsp);
    }
}

#endif /* HAVE_VMX128 */
