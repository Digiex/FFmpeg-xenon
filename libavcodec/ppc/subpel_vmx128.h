/*
 * Subpixel motion compensation in VMX128, in floats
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

#ifndef AVCODEC_PPC_SUBPEL_VMX128_H
#define AVCODEC_PPC_SUBPEL_VMX128_H

#include <stddef.h>
#include <stdint.h>

#include "libavutil/common.h"
#include "vmx128.h"

#define SPLATW(v, n) ((vec_f)SPLAT_WORD(v, n))

/* Filters of up to 8 taps, the middle ones of 8 floats, which the filter's
 * divisor is in: a sum of 10-bit pixels and 7-bit coefficients takes 19 bits at
 * most, and so is exact in floats with 24, as are a half more and its floor. */

#define STRIP 16            /* pixels of a row done at a time */
#define MAX_ROWS (64 + 7)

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

/* The sums of n vectors of pixels by the taps of the middle ntaps of t,
 * TAP(k, i) being those tap k takes for vector i, plus a half. In two halves,
 * as each step waits for the last. */
#define FILTER(sum, t, ntaps, n, TAP)                                            \
    do {                                                                         \
        const int f_ = 4 - (ntaps) / 2, m_ = 4;                                  \
        vec_f odd_[4];                                                           \
        _Pragma("GCC unroll 4")                                                  \
        for (int i_ = 0; i_ < (n); i_++) {                                       \
            sum[i_]  = vec_madd((t).c[f_], TAP(f_, i_), half());                 \
            odd_[i_] = vec_madd((t).c[m_], TAP(m_, i_), (vec_f)vec_splat_u32(0));\
        }                                                                        \
        _Pragma("GCC unroll 3")                                                  \
        for (int k_ = 1; k_ < (ntaps) / 2; k_++) {                               \
            _Pragma("GCC unroll 4")                                              \
            for (int i_ = 0; i_ < (n); i_++) {                                   \
                sum[i_]  = vec_madd((t).c[f_ + k_], TAP(f_ + k_, i_), sum[i_]);  \
                odd_[i_] = vec_madd((t).c[m_ + k_], TAP(m_ + k_, i_), odd_[i_]); \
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

static av_always_inline void filter_h(vec_f *sum, const uint8_t *src, const Taps *t, int ntaps, int n,
                                      const int high)
{
    const int first = 4 - ntaps / 2;
    vec_f in[6];
    load_floats(in, src - ((3 - first) << high), n + 2, high);
#define TAP_H(k, i) from_pixel(in, (k) - first + 4 * (i))
    FILTER(sum, *t, ntaps, n, TAP_H);
}

/* A strip of n vectors across and h rows, with filters of taps_h and taps_v taps. */
static av_always_inline void strip(uint8_t *dst, ptrdiff_t dst_stride, const uint8_t *src, ptrdiff_t src_stride,
                                   int h, const float *fx, const float *fy, int n, const int high, const int avg,
                                   const int taps_h, const int taps_v)
{
    const int first = 4 - taps_v / 2;
    vec_f rows[MAX_ROWS * 4], sum[4];
    Taps t;

    if (fx) {
        t = taps(fx);
        if (!fy) {
            do {
                filter_h(sum, src, &t, taps_h, n, high);
                store_floats(dst, sum, n, high, avg);
                src += src_stride;
                dst += dst_stride;
            } while (--h);
            return;
        }
    }

    src -= (3 - first) * src_stride;
    for (int y = 0; y < h + taps_v - 1; y++) {
        vec_f *row = rows + y * n;
        if (fx) {
            /* Rounded and clipped, as the C functions keep pixels between the passes. */
            const vec_f max = vec_ctf(high ? vec_sr(vec_splat_u32(-1), vec_sub(vec_splat_u32(11), vec_splat_u32(-11)))
                                           : vec_sr(vec_splat_u32(-1), vec_sub(vec_splat_u32(12), vec_splat_u32(-12))), 0);
            filter_h(sum, src, &t, taps_h, n, high);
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
#define TAP_V(k, i) vec_ld(16 * (((k) - first) * n + (i)), row)
        FILTER(sum, t, taps_v, n, TAP_V);
        store_floats(dst, sum, n, high, avg);
        dst += dst_stride;
    }
}

static av_always_inline void subpel_mc(uint8_t *dst, ptrdiff_t dst_stride, const uint8_t *src,
                                       ptrdiff_t src_stride, int w, int h, const float *fx, const float *fy,
                                       const int high, const int avg, const int taps_h, const int taps_v)
{
    const int n = FFMIN(w, STRIP) / 4;
    for (int x = 0; x < w; x += STRIP)
        strip(dst + (x << high), dst_stride, src + (x << high), src_stride, h, fx, fy, n, high, avg,
              taps_h, taps_v);
}

#endif /* AVCODEC_PPC_SUBPEL_VMX128_H */
