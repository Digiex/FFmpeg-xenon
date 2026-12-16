/*
 * VC-1 and WMV3 DSP functions in VMX128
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
 * multiplies: every multiply is shifts and adds. The results are the C
 * functions', bit for bit, whatever the input.
 *
 * Destinations are as aligned as the blocks of a picture are (to their width),
 * and line sizes are multiples of 16, as for the rest of FFmpeg's AltiVec code.
 * Sources of motion compensation may be at any address; the aligned loads never
 * leave the quadwords the needed bytes are in.
 */

#include "config.h"

#include "vc1dsp_vmx128.h"

#if HAVE_VMX128

#include "libavutil/attributes.h"
#include "libavutil/common.h"
#include "libavutil/ppc/util_altivec.h"

#define SPLAT16(x) { x, x, x, x, x, x, x, x }

/* vec_splat(), which GCC may compile to a store, two copies by the integer unit
 * and a load, each waiting for the one before to reach the cache. */
#define SPLAT_BYTE(v, n)                                                         \
    ({ vec_u8 r_; __asm__ ("vspltb %0,%1,%2" : "=v" (r_) : "v" (v), "i" (n)); r_; })
#define SPLAT_WORD(v, n)                                                         \
    ({ vec_u32 r_; __asm__ ("vspltw %0,%1,%2" : "=v" (r_) : "v" (v), "i" (n)); r_; })

/* A number from 0 to 255 in every byte, without a trip through memory: the
 * shift vectors of "addresses" that are its halves. */
static av_always_inline vec_u8 splat_byte(unsigned n)
{
    const vec_u8 hi = SPLAT_BYTE(vec_lvsl(0, (const uint8_t *)(uintptr_t)(n >> 4)), 0);
    const vec_u8 lo = SPLAT_BYTE(vec_lvsl(0, (const uint8_t *)(uintptr_t)(n & 15)), 0);
    return vec_or(vec_sl(hi, vec_splat_u8(4)), lo);
}

static av_always_inline vec_s16 wide_h(vec_u8 v)
{
    return (vec_s16)vec_mergeh(vec_splat_u8(0), v);
}

static av_always_inline vec_s16 wide_l(vec_u8 v)
{
    return (vec_s16)vec_mergel(vec_splat_u8(0), v);
}

/* n bytes from p, at any alignment; what follows them is undefined. */
static av_always_inline vec_u8 load(const uint8_t *p, int n)
{
    return vec_perm(vec_ld(0, p), vec_ld(n - 1, p), vec_lvsl(0, p));
}

/* The vec_perm() control that takes the 8 bytes at p from their quadword, as
 * halfwords, with a zero vector for its second operand. */
static av_always_inline vec_u8 widener(const uint8_t *p)
{
    return vec_mergeh((vec_u8)vec_splat_s8(-16), vec_lvsl(0, p));
}

/* Stores the first w bytes (4, 8 or 16) of v, p being aligned to as much. With
 * 8, v's second half has to be the same as its first. */
static av_always_inline void store(uint8_t *p, vec_u8 v, int w)
{
    if (w == 16) {
        vec_st(v, 0, p);
    } else if (w == 8) {
        vec_ste((vec_u32)v, 0, (uint32_t *)p);
        vec_ste((vec_u32)v, 4, (uint32_t *)p);
    } else {
        vec_ste(SPLAT_WORD(v, 0), 0, (uint32_t *)p);
    }
}

/* Motion compensation: the bicubic filters.
 *
 * The sums of a picture's bytes fit in 16 bits, but not those of the second of
 * two passes, which go up to 41884. They do span less than 65536, the lowest
 * being -9180, so they are taken modulo 65536 and 12288 too low, and the 96
 * this makes after the shift by 7 is added back. */

static const vec_s16 rnd_1d[2][2] = {       /* [half][r] */
    { SPLAT16(32), SPLAT16(31) }, { SPLAT16(8), SPLAT16(7) }
};
static const vec_s16 rnd_2d_ver[3][2] = {   /* [quarter filters of the two][rnd] */
    { SPLAT16(0), SPLAT16(1) }, { SPLAT16(3), SPLAT16(4) }, { SPLAT16(15), SPLAT16(16) }
};
static const vec_s16 rnd_2d_hor[2] = { SPLAT16(64 - 12288), SPLAT16(63 - 12288) };

/* The filter between b and c, a quarter (1), half (2) or three quarters (3) of
 * the way, plus k, shifted right. */
static av_always_inline vec_s16 mspel(vec_s16 a, vec_s16 b, vec_s16 c, vec_s16 d,
                                      vec_s16 k, int mode, int shift)
{
    vec_u16 ua = (vec_u16)a, ub = (vec_u16)b, uc = (vec_u16)c, ud = (vec_u16)d;
    vec_u16 sum;

    if (mode == 2) {    /* 9 * (b + c) - (a + d) */
        const vec_u16 bc = vec_add(ub, uc);
        sum = vec_sub(vec_add(vec_sl(bc, vec_splat_u16(3)), bc), vec_add(ua, ud));
    } else {            /* 53 * b + 18 * c - 4 * a - 3 * d */
        if (mode == 3) {
            FFSWAP(vec_u16, ua, ud);
            FFSWAP(vec_u16, ub, uc);
        }
        sum = vec_add(vec_sl(vec_add(vec_add(vec_add(ub, ub), ub), uc), vec_splat_u16(4)),
                      vec_sl(vec_sub(vec_sub(ub, ua), ud), vec_splat_u16(2)));
        sum = vec_add(sum, vec_add(vec_add(vec_add(uc, uc), ub), ud));
    }
    return vec_sra((vec_s16)vec_add(sum, (vec_u16)k), vec_splat_u16(shift));
}

static av_always_inline void mspel_put(uint8_t *dst, vec_s16 h, vec_s16 l, int w, int avg)
{
    vec_u8 v = vec_packsu(h, l);
    if (avg)
        v = vec_avg(vec_ld(0, dst), v);
    store(dst, v, w);
}

static av_always_inline void mspel_mc(uint8_t *dst, const uint8_t *src, ptrdiff_t stride,
                                      int hmode, int vmode, int rnd, int w, int avg)
{
    if (!hmode && !vmode) {
        for (int i = 0; i < w; i++) {
            vec_u8 v = load(src, w);
            if (w == 8)
                v = vec_sld(vec_sld(v, v, 8), v, 8);
            if (avg)
                v = vec_avg(vec_ld(0, dst), v);
            store(dst, v, w);
            dst += stride;
            src += stride;
        }
    } else if (!vmode) {
        const vec_s16 k = rnd_1d[hmode == 2][rnd];
#define FILTER(a, b, c, d) mspel(a, b, c, d, k, hmode, hmode == 2 ? 4 : 6)
        src--;
        for (int i = 0; i < w; i++) {
            const vec_u8 m = vec_lvsl(0, src);
            const vec_u8 a = vec_perm(vec_ld(0, src), vec_ld(w == 16 ? 15 : 10, src), m);
            const vec_u8 e = w == 16 ? vec_perm(vec_ld(16, src), vec_ld(18, src), m) : a;
            const vec_u8 b = vec_sld(a, e, 1), c = vec_sld(a, e, 2), d = vec_sld(a, e, 3);
            vec_s16 h, l;
            h = l = FILTER(wide_h(a), wide_h(b), wide_h(c), wide_h(d));
            if (w == 16)
                l = FILTER(wide_l(a), wide_l(b), wide_l(c), wide_l(d));
            mspel_put(dst, h, l, w, avg);
            dst += stride;
            src += stride;
        }
#undef FILTER
    } else if (!hmode) {
        const vec_s16 k = rnd_1d[vmode == 2][!rnd];
        const vec_u8 r0 = load(src - stride, w), r1 = load(src, w), r2 = load(src + stride, w);
        vec_s16 ah = wide_h(r0), bh = wide_h(r1), ch = wide_h(r2);
        vec_s16 al = wide_l(r0), bl = wide_l(r1), cl = wide_l(r2);
#define FILTER(a, b, c, d) mspel(a, b, c, d, k, vmode, vmode == 2 ? 4 : 6)
        src += 2 * stride;
        for (int i = 0; i < w; i++) {
            const vec_u8 r3 = load(src, w);
            const vec_s16 dh = wide_h(r3), dl = wide_l(r3);
            vec_s16 h, l;
            h = l = FILTER(ah, bh, ch, dh);
            if (w == 16)
                l = FILTER(al, bl, cl, dl);
            mspel_put(dst, h, l, w, avg);
            ah = bh; bh = ch; ch = dh;
            al = bl; bl = cl; cl = dl;
            dst += stride;
            src += stride;
        }
#undef FILTER
    } else {
        /* Down, then across, a row at a time: from a pixel before the block to
         * two after it. */
        const int quarters = (hmode != 2) + (vmode != 2);
        const vec_s16 kv = rnd_2d_ver[quarters][rnd], kh = rnd_2d_hor[rnd];
        const vec_s16 back = vec_sl(vec_splat_s16(12), vec_splat_u16(3));
        vec_s16 a0, a1, a2, b0, b1, b2, c0, c1, c2, d0, d1, d2;
#define LOAD_ROW(v0, v1, v2)                                                     \
        do {                                                                     \
            const vec_u8 m = vec_lvsl(0, src);                                   \
            const vec_u8 v = vec_perm(vec_ld(0, src), vec_ld(w == 16 ? 15 : 10, src), m); \
            v0 = wide_h(v);                                                      \
            v1 = wide_l(v);                                                      \
            v2 = w == 16 ? wide_h(vec_perm(vec_ld(16, src), vec_ld(18, src), m)) : v1; \
            src += stride;                                                       \
        } while (0)
#define VER(a, b, c, d) mspel(a, b, c, d, kv, vmode, quarters == 2 ? 5 : quarters ? 3 : 1)
#define HOR(s, t) vec_add(mspel(s, vec_sld(s, t, 2), vec_sld(s, t, 4), vec_sld(s, t, 6), \
                                kh, hmode, 7), back)
        src -= stride + 1;
        LOAD_ROW(a0, a1, a2);
        LOAD_ROW(b0, b1, b2);
        LOAD_ROW(c0, c1, c2);
        for (int i = 0; i < w; i++) {
            vec_s16 t0, t1, h, l;
            LOAD_ROW(d0, d1, d2);
            t0 = VER(a0, b0, c0, d0);
            t1 = VER(a1, b1, c1, d1);
            h  = l = HOR(t0, t1);
            if (w == 16) {
                const vec_s16 t2 = VER(a2, b2, c2, d2);
                l = HOR(t1, t2);
            }
            mspel_put(dst, h, l, w, avg);
            a0 = b0; b0 = c0; c0 = d0;
            a1 = b1; b1 = c1; c1 = d1;
            a2 = b2; b2 = c2; c2 = d2;
            dst += stride;
        }
#undef HOR
#undef VER
#undef LOAD_ROW
    }
}

#define MSPEL(op, avg, h, v)                                                     \
static void op ## _mspel16_mc ## h ## v ## _vmx128(uint8_t *dst, const uint8_t *src, \
                                                   ptrdiff_t stride, int rnd)    \
{                                                                                \
    mspel_mc(dst, src, stride, h, v, rnd, 16, avg);                              \
}                                                                                \
static void op ## _mspel8_mc ## h ## v ## _vmx128(uint8_t *dst, const uint8_t *src, \
                                                  ptrdiff_t stride, int rnd)     \
{                                                                                \
    mspel_mc(dst, src, stride, h, v, rnd, 8, avg);                               \
}
#define MSPEL_ROW(op, avg, v)                                                    \
    MSPEL(op, avg, 0, v) MSPEL(op, avg, 1, v) MSPEL(op, avg, 2, v) MSPEL(op, avg, 3, v)
#define MSPEL_ALL(op, avg)                                                       \
    MSPEL_ROW(op, avg, 0) MSPEL_ROW(op, avg, 1) MSPEL_ROW(op, avg, 2) MSPEL_ROW(op, avg, 3)

MSPEL_ALL(put, 0)
MSPEL_ALL(avg, 1)

/* Chroma: bilinear, at quarters of a pixel in VC-1 (x and y are in eighths, and
 * even). With x and y in quarters, the C filter's sum is 4 times that of
 * (4-x)(4-y), x(4-y), (4-x)y and xy times the four pixels, and its rounding and
 * the shift that follows go the same way. */

static void (*chroma_c[2])(uint8_t *dst, const uint8_t *src, ptrdiff_t stride,
                           int h, int x, int y);    /* put and avg, for odd x or y */

/* 4 * a + n * (b - a) */
static av_always_inline vec_s16 lerp4(vec_s16 a, vec_s16 b, int n)
{
    const vec_u16 one = vec_splat_u16(1), two = vec_splat_u16(2);
    switch (n) {
    case 0:  return vec_sl(a, two);
    case 1:  return vec_add(vec_sl(a, two), vec_sub(b, a));
    case 2:  return vec_sl(vec_add(a, b), one);
    default: return vec_add(vec_sl(b, two), vec_sub(a, b));
    }
}

static av_always_inline vec_s16 chroma_row(const uint8_t *src, int x)
{
    const vec_u8 v = load(src, x ? 9 : 8);
    return lerp4(wide_h(v), wide_h(vec_sld(v, v, 1)), x);
}

static av_always_inline void chroma_mc8(uint8_t *dst, const uint8_t *src, ptrdiff_t stride,
                                        int h, int x, int y, int avg)
{
    const vec_s16 k = vec_splat_s16(7);
    vec_s16 above = chroma_row(src, x);
    for (int i = 0; i < h; i++) {
        vec_s16 below = above, sum;
        vec_u8 v;
        src += stride;
        if (y || i < h - 1)
            below = chroma_row(src, x);
        sum = vec_sra(vec_add(lerp4(above, below, y), k), vec_splat_u16(4));
        v   = vec_packsu(sum, sum);
        if (avg)
            v = vec_avg(vec_ld(0, dst), v);
        store(dst, v, 8);
        above = below;
        dst  += stride;
    }
}

#define CHROMA_CASE(x, y, avg)                                                   \
    case (x) * 4 + (y): chroma_mc8(dst, src, stride, h, x, y, avg); break;
#define CHROMA_CASES(x, avg)                                                     \
    CHROMA_CASE(x, 0, avg) CHROMA_CASE(x, 1, avg) CHROMA_CASE(x, 2, avg) CHROMA_CASE(x, 3, avg)
#define CHROMA(op, avg)                                                          \
static void op ## _no_rnd_chroma_mc8_vmx128(uint8_t *dst, const uint8_t *src,    \
                                            ptrdiff_t stride, int h, int x, int y) \
{                                                                                \
    if ((x | y) & 1) {                                                           \
        chroma_c[avg](dst, src, stride, h, x, y);                                \
        return;                                                                  \
    }                                                                            \
    switch (x * 2 + y / 2) {                                                     \
    CHROMA_CASES(0, avg) CHROMA_CASES(1, avg) CHROMA_CASES(2, avg) CHROMA_CASES(3, avg) \
    }                                                                            \
}

CHROMA(put, 0)
CHROMA(avg, 1)

/* The loop filter, on 8 columns of an edge between p1 and q1, in halfwords.
 * Returns whether it changed them. */
static av_always_inline int loop_filter(vec_s16 p4, vec_s16 p3, vec_s16 p2, vec_s16 *pp1,
                                        vec_s16 *pq1, vec_s16 q2, vec_s16 q3, vec_s16 q4,
                                        vec_s16 pq)
{
    /* Whether the third column of 4 is filtered goes for the other three. */
    static const vec_u8 third = { 4, 5, 4, 5, 4, 5, 4, 5, 12, 13, 12, 13, 12, 13, 12, 13 };
    const vec_s16 zero = vec_splat_s16(0), four = vec_splat_s16(4);
    const vec_u16 one = vec_splat_u16(1), two = vec_splat_u16(2), three = vec_splat_u16(3);
    const vec_u16 sign = vec_splat_u16(15);
    const vec_s16 p1 = *pp1, q1 = *pq1;
#define EDGE(a, b, c, d) /* (2 * (a - d) - 5 * (b - c) + 4) >> 3 */              \
    vec_sra(vec_add(vec_sub(vec_sl(vec_sub(a, d), one),                          \
                            vec_add(vec_sl(vec_sub(b, c), two), vec_sub(b, c))), four), three)
#define ABS(a) vec_max(a, vec_sub(zero, a))
    const vec_s16 a0   = EDGE(p2, p1, q1, q2);
    const vec_s16 a1   = EDGE(p4, p3, p2, p1);
    const vec_s16 a2   = EDGE(q1, q2, q3, q4);
    const vec_s16 abs0 = ABS(a0);
    const vec_s16 a3   = vec_min(ABS(a1), ABS(a2));
    const vec_s16 step = vec_sub(p1, q1);
    const vec_s16 step_sign = vec_sra(step, sign);
    const vec_s16 clip = vec_sra(ABS(step), one);
    const vec_s16 less = vec_sub(abs0, a3);
#undef ABS
#undef EDGE
    vec_s16 mask = (vec_s16)vec_and(vec_and(vec_cmpgt(pq, abs0), vec_cmpgt(abs0, a3)),
                                    vec_cmpgt(clip, zero));
    vec_s16 d;

    mask = vec_and(mask, vec_perm(mask, mask, third));
    mask = vec_and(mask, vec_xor(vec_sra(a0, sign), step_sign));
    if (vec_all_eq(mask, zero))
        return 0;

    d = vec_sra(vec_add(vec_sl(less, two), less), three);
    d = vec_min(d, clip);
    d = vec_sub(vec_xor(d, step_sign), step_sign);
    d = vec_and(d, mask);
    *pp1 = vec_sub(p1, d);
    *pq1 = vec_add(q1, d);
    return 1;
}

static av_always_inline void v_loop_filter(uint8_t *src, ptrdiff_t stride, int pq, int w)
{
    const vec_s16 vpq = wide_h(splat_byte(pq));
    const vec_u8 v0 = vec_ld(0, src - 4 * stride), v1 = vec_ld(0, src - 3 * stride);
    const vec_u8 v2 = vec_ld(0, src - 2 * stride), v3 = vec_ld(0, src - 1 * stride);
    const vec_u8 v4 = vec_ld(0, src),              v5 = vec_ld(0, src + 1 * stride);
    const vec_u8 v6 = vec_ld(0, src + 2 * stride), v7 = vec_ld(0, src + 3 * stride);

    if (w == 16) {
        vec_s16 ph = wide_h(v3), qh = wide_h(v4), pl = wide_l(v3), ql = wide_l(v4);
        int changed;
        changed  = loop_filter(wide_h(v0), wide_h(v1), wide_h(v2), &ph, &qh,
                               wide_h(v5), wide_h(v6), wide_h(v7), vpq);
        changed |= loop_filter(wide_l(v0), wide_l(v1), wide_l(v2), &pl, &ql,
                               wide_l(v5), wide_l(v6), wide_l(v7), vpq);
        if (changed) {
            vec_st(vec_packsu(ph, pl), 0, src - stride);
            vec_st(vec_packsu(qh, ql), 0, src);
        }
    } else {
        const vec_u8 m = widener(src), z = vec_splat_u8(0);
#define WIDE(v) (vec_s16)vec_perm(v, z, m)
        vec_s16 p = WIDE(v3), q = WIDE(v4);
        if (loop_filter(WIDE(v0), WIDE(v1), WIDE(v2), &p, &q, WIDE(v5), WIDE(v6), WIDE(v7), vpq)) {
            store(src - stride, vec_packsu(p, p), w);
            store(src,          vec_packsu(q, q), w);
        }
#undef WIDE
    }
}

/* 4 or 8 rows, whose 8 pixels around the edge are turned into columns. */
static av_always_inline void h_loop_filter(uint8_t *src, ptrdiff_t stride, vec_s16 pq, int h)
{
    const vec_u8 z = vec_splat_u8(0);
    const uint8_t *s = src - 4;
    const vec_u8 r0 = load(s,              8), r1 = load(s + 1 * stride, 8);
    const vec_u8 r2 = load(s + 2 * stride, 8), r3 = load(s + 3 * stride, 8);
    const vec_u8 r4 = h == 8 ? load(s + 4 * stride, 8) : z;
    const vec_u8 r5 = h == 8 ? load(s + 5 * stride, 8) : z;
    const vec_u8 r6 = h == 8 ? load(s + 6 * stride, 8) : z;
    const vec_u8 r7 = h == 8 ? load(s + 7 * stride, 8) : z;
    const vec_u8 a = vec_mergeh(r0, r4), b = vec_mergeh(r1, r5);
    const vec_u8 c = vec_mergeh(r2, r6), d = vec_mergeh(r3, r7);
    const vec_u8 ach = vec_mergeh(a, c), acl = vec_mergel(a, c);
    const vec_u8 bdh = vec_mergeh(b, d), bdl = vec_mergel(b, d);
    const vec_u8 c01 = vec_mergeh(ach, bdh), c23 = vec_mergel(ach, bdh);
    const vec_u8 c45 = vec_mergeh(acl, bdl), c67 = vec_mergel(acl, bdl);
    vec_s16 p = wide_l(c23), q = wide_h(c45);

    if (loop_filter(wide_h(c01), wide_l(c01), wide_h(c23), &p, &q,
                    wide_l(c45), wide_h(c67), wide_l(c67), pq)) {
        const vec_u8 v = vec_packsu(p, q);
#define ROW(n)                                                                   \
        vec_ste(SPLAT_BYTE(v, n),     -1, src + n * stride);                     \
        vec_ste(SPLAT_BYTE(v, n + 8),  0, src + n * stride);
        ROW(0) ROW(1) ROW(2) ROW(3)
        if (h == 8) {
            ROW(4) ROW(5) ROW(6) ROW(7)
        }
#undef ROW
    }
}

static void vc1_v_loop_filter4_vmx128(uint8_t *src, ptrdiff_t stride, int pq)
{
    v_loop_filter(src, stride, pq, 4);
}

static void vc1_v_loop_filter8_vmx128(uint8_t *src, ptrdiff_t stride, int pq)
{
    v_loop_filter(src, stride, pq, 8);
}

static void vc1_v_loop_filter16_vmx128(uint8_t *src, ptrdiff_t stride, int pq)
{
    v_loop_filter(src, stride, pq, 16);
}

static void vc1_h_loop_filter4_vmx128(uint8_t *src, ptrdiff_t stride, int pq)
{
    h_loop_filter(src, stride, wide_h(splat_byte(pq)), 4);
}

static void vc1_h_loop_filter8_vmx128(uint8_t *src, ptrdiff_t stride, int pq)
{
    h_loop_filter(src, stride, wide_h(splat_byte(pq)), 8);
}

static void vc1_h_loop_filter16_vmx128(uint8_t *src, ptrdiff_t stride, int pq)
{
    const vec_s16 vpq = wide_h(splat_byte(pq));
    h_loop_filter(src,              stride, vpq, 8);
    h_loop_filter(src + 8 * stride, stride, vpq, 8);
}

/* The inverse transforms, in halfwords.
 *
 * Each output is the sum or the difference of an even and an odd part, which
 * are computed modulo 65536. Their weights add up to 46 at most, so they are
 * exact for inputs of up to 710; halving the sum with vec_avg(), which keeps its
 * 17th bit, makes the outputs exact as well. Blocks beyond that, rare ones, go
 * to the functions that compute in words. */

static void (*inv_trans_8x8_words)(int16_t *block);
static void (*inv_trans_8x4_words)(uint8_t *dest, ptrdiff_t stride, int16_t *block);
static void (*inv_trans_4x8_words)(uint8_t *dest, ptrdiff_t stride, int16_t *block);
static void (*inv_trans_4x4_words)(uint8_t *dest, ptrdiff_t stride, int16_t *block);

static av_always_inline int too_big(vec_s16 min, vec_s16 max)
{
    static const vec_s16 limit = SPLAT16(710);
    return vec_any_gt(vec_max(max, vec_subs(vec_splat_s16(0), min)), limit);
}

static av_always_inline int too_big4(const vec_s16 s[4])
{
    return too_big(vec_min(vec_min(s[0], s[1]), vec_min(s[2], s[3])),
                   vec_max(vec_max(s[0], s[1]), vec_max(s[2], s[3])));
}

static av_always_inline int too_big8(const vec_s16 s[8])
{
    return too_big(vec_min(vec_min(vec_min(s[0], s[1]), vec_min(s[2], s[3])),
                           vec_min(vec_min(s[4], s[5]), vec_min(s[6], s[7]))),
                   vec_max(vec_max(vec_max(s[0], s[1]), vec_max(s[2], s[3])),
                           vec_max(vec_max(s[4], s[5]), vec_max(s[6], s[7]))));
}

/* (even + o + round) >> shift, where e is even + round - 1. */
#define SUM(e, o)  vec_sra(vec_avg(e, o), shift1)
/* (even - o + round) >> shift, where e is even + round. */
#define DIFF(e, o) vec_sra(vec_avg(e, vec_nor(o, o)), shift1)

/* 8 points; the second pass rounds its last four up by one more. */
static av_always_inline void idct8(vec_s16 s[8], int second)
{
    const vec_u16 one = vec_splat_u16(1), two = vec_splat_u16(2);
    const vec_u16 three = vec_splat_u16(3), four = vec_splat_u16(4);
    const vec_u16 shift1 = second ? vec_splat_u16(6) : two;
    const vec_s16 more   = second ? vec_splat_s16(2) : vec_splat_s16(1);
    const vec_s16 round1 = second ? vec_sub(vec_sl(vec_splat_s16(1), vec_splat_u16(6)), vec_splat_s16(1))
                                  : vec_splat_s16(3);
    const vec_s16 s0 = s[0], s1 = s[1], s2 = s[2], s3 = s[3];
    const vec_s16 s4 = s[4], s5 = s[5], s6 = s[6], s7 = s[7];
    const vec_s16 add = vec_sl(vec_add(s0, s4), two), sub = vec_sl(vec_sub(s0, s4), two);
    const vec_s16 t1 = vec_add(vec_add(vec_add(add, add), add), round1);    /* 12 * (s0 + s4) */
    const vec_s16 t2 = vec_add(vec_add(vec_add(sub, sub), sub), round1);    /* 12 * (s0 - s4) */
    /* 16 * s2 +  6 * s6,  6 * s2 - 16 * s6 */
    const vec_s16 t3 = vec_add(vec_sl(s2, four), vec_sl(vec_add(vec_add(s6, s6), s6), one));
    const vec_s16 t4 = vec_sub(vec_sl(vec_add(vec_add(s2, s2), s2), one), vec_sl(s6, four));
    const vec_s16 e0 = vec_add(t1, t3), e1 = vec_add(t2, t4);
    const vec_s16 e2 = vec_sub(t2, t4), e3 = vec_sub(t1, t3);
    /* 16 * s1 + 15 * s3 +  9 * s5 +  4 * s7 */
    const vec_s16 o0 = vec_add(vec_add(vec_sl(vec_add(s1, s3), four), vec_sl(s5, three)),
                               vec_add(vec_sl(s7, two), vec_sub(s5, s3)));
    /* 15 * s1 -  4 * s3 - 16 * s5 -  9 * s7 */
    const vec_s16 o1 = vec_sub(vec_sub(vec_sl(vec_sub(s1, s5), four), vec_sl(s7, three)),
                               vec_add(vec_sl(s3, two), vec_add(s1, s7)));
    /*  9 * s1 - 16 * s3 +  4 * s5 + 15 * s7 */
    const vec_s16 o2 = vec_add(vec_add(vec_sl(vec_sub(s7, s3), four), vec_sl(s1, three)),
                               vec_add(vec_sl(s5, two), vec_sub(s1, s7)));
    /*  4 * s1 -  9 * s3 + 15 * s5 - 16 * s7 */
    const vec_s16 o3 = vec_sub(vec_add(vec_sl(vec_sub(s5, s7), four), vec_sl(s1, two)),
                               vec_add(vec_sl(s3, three), vec_add(s3, s5)));

    s[0] = SUM(e0, o0);
    s[1] = SUM(e1, o1);
    s[2] = SUM(e2, o2);
    s[3] = SUM(e3, o3);
    s[4] = DIFF(vec_add(e3, more), o3);
    s[5] = DIFF(vec_add(e2, more), o2);
    s[6] = DIFF(vec_add(e1, more), o1);
    s[7] = DIFF(vec_add(e0, more), o0);
}

static av_always_inline void idct4(vec_s16 s[4], int second)
{
    const vec_u16 one = vec_splat_u16(1), two = vec_splat_u16(2), four = vec_splat_u16(4);
    const vec_u16 shift1 = second ? vec_splat_u16(6) : two;
    const vec_s16 more   = vec_splat_s16(1);
    const vec_s16 round1 = second ? vec_sub(vec_sl(more, vec_splat_u16(6)), more) : vec_splat_s16(3);
    const vec_s16 s0 = s[0], s1 = s[1], s2 = s[2], s3 = s[3];
    const vec_s16 add = vec_add(s0, s2), sub = vec_sub(s0, s2);
    const vec_s16 e0 = vec_add(vec_add(vec_sl(add, four), add), round1);    /* 17 * (s0 + s2) */
    const vec_s16 e1 = vec_add(vec_add(vec_sl(sub, four), sub), round1);    /* 17 * (s0 - s2) */
    const vec_s16 d  = vec_sl(vec_sub(s3, s1), one);
    const vec_s16 t  = vec_add(vec_sl(d, two), d);                          /* 10 * (s3 - s1) */
    const vec_s16 o0 = vec_add(t, vec_sl(s1, vec_splat_u16(5)));            /* 22 * s1 + 10 * s3 */
    const vec_s16 o1 = vec_add(t, vec_sl(vec_add(vec_add(s3, s3), s3), two)); /* 22 * s3 - 10 * s1 */

    s[0] = SUM(e0, o0);
    s[1] = DIFF(vec_add(e1, more), o1);
    s[2] = SUM(e1, o1);
    s[3] = DIFF(vec_add(e0, more), o0);
}

/* 8 vectors' first 4 halfwords, rows for columns, into 4 vectors of 8. */
static av_always_inline void transpose_8x4(vec_s16 d[4], const vec_s16 s[8])
{
    const vec_s16 a = vec_mergeh(s[0], s[4]), b = vec_mergeh(s[1], s[5]);
    const vec_s16 c = vec_mergeh(s[2], s[6]), e = vec_mergeh(s[3], s[7]);
    const vec_s16 ach = vec_mergeh(a, c), acl = vec_mergel(a, c);
    const vec_s16 beh = vec_mergeh(b, e), bel = vec_mergel(b, e);
    d[0] = vec_mergeh(ach, beh);
    d[1] = vec_mergel(ach, beh);
    d[2] = vec_mergeh(acl, bel);
    d[3] = vec_mergel(acl, bel);
}

/* The other way: 4 vectors of 8 into 8 vectors' first 4 halfwords. */
static av_always_inline void transpose_4x8(vec_s16 d[8], const vec_s16 s[4])
{
    const vec_s16 a = vec_mergeh(s[0], s[2]), b = vec_mergel(s[0], s[2]);
    const vec_s16 c = vec_mergeh(s[1], s[3]), e = vec_mergel(s[1], s[3]);
    d[0] = vec_mergeh(a, c);
    d[1] = vec_sld(d[0], d[0], 8);
    d[2] = vec_mergel(a, c);
    d[3] = vec_sld(d[2], d[2], 8);
    d[4] = vec_mergeh(b, e);
    d[5] = vec_sld(d[4], d[4], 8);
    d[6] = vec_mergel(b, e);
    d[7] = vec_sld(d[6], d[6], 8);
}

/* 4 vectors' first 4 halfwords, rows for columns; all of s[0] and s[2] counts. */
static av_always_inline void transpose_4x4(vec_s16 s[4])
{
    const vec_s16 a = vec_mergeh(s[0], s[2]), b = vec_mergeh(s[1], s[3]);
    s[0] = vec_mergeh(a, b);
    s[1] = vec_sld(s[0], s[0], 8);
    s[2] = vec_mergel(a, b);
    s[3] = vec_sld(s[2], s[2], 8);
}

static av_always_inline void add_rows(uint8_t *dest, ptrdiff_t stride, const vec_s16 *s, int w, int h)
{
    const vec_u8 m = widener(dest), z = vec_splat_u8(0);
#pragma GCC unroll 8
    for (int i = 0; i < h; i++) {
        const vec_s16 v = vec_add((vec_s16)vec_perm(vec_ld(0, dest), z, m), s[i]);
        store(dest, vec_packsu(v, v), w);
        dest += stride;
    }
}

static void vc1_inv_trans_8x8_vmx128(int16_t block[64])
{
    vec_s16 s[8];

#pragma GCC unroll 8
    for (int i = 0; i < 8; i++)
        s[i] = vec_ld(16 * i, block);
    if (too_big8(s))
        goto words;
    idct8(s, 0);
    if (too_big8(s))
        goto words;
    TRANSPOSE8(s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7]);
    idct8(s, 1);
#pragma GCC unroll 8
    for (int i = 0; i < 8; i++)
        vec_st(s[i], 16 * i, block);
    return;
words:
    inv_trans_8x8_words(block);
}

static void vc1_inv_trans_8x4_vmx128(uint8_t *dest, ptrdiff_t stride, int16_t *block)
{
    vec_s16 r[4], s[8];

#pragma GCC unroll 4
    for (int i = 0; i < 4; i++)
        r[i] = vec_ld(16 * i, block);
    if (too_big4(r))
        goto words;
    transpose_4x8(s, r);
    idct8(s, 0);
    transpose_8x4(r, s);
    if (too_big4(r))
        goto words;
    idct4(r, 1);
    add_rows(dest, stride, r, 8, 4);
    return;
words:
    inv_trans_8x4_words(dest, stride, block);
}

static void vc1_inv_trans_4x8_vmx128(uint8_t *dest, ptrdiff_t stride, int16_t *block)
{
    const vec_u8 m = vec_lvsl(0, (const uint8_t *)block);
    vec_s16 r[4], s[8];

#pragma GCC unroll 8
    for (int i = 0; i < 8; i++) {
        const vec_s16 v = vec_ld(16 * i, block);
        s[i] = vec_perm(v, v, m);
    }
    transpose_8x4(r, s);
    if (too_big4(r))
        goto words;
    idct4(r, 0);
    if (too_big4(r))
        goto words;
    transpose_4x8(s, r);
    idct8(s, 1);
    add_rows(dest, stride, s, 4, 8);
    return;
words:
    inv_trans_4x8_words(dest, stride, block);
}

static void vc1_inv_trans_4x4_vmx128(uint8_t *dest, ptrdiff_t stride, int16_t *block)
{
    const vec_u8 m = vec_lvsl(0, (const uint8_t *)block);
    vec_s16 s[4];

#pragma GCC unroll 4
    for (int i = 0; i < 4; i++) {
        const vec_s16 v = vec_ld(16 * i, block);
        s[i] = vec_perm(v, v, m);
    }
    transpose_4x4(s);
    if (too_big(vec_min(s[0], s[2]), vec_max(s[0], s[2])))
        goto words;
    idct4(s, 0);
    transpose_4x4(s);
    if (too_big(vec_min(s[0], s[2]), vec_max(s[0], s[2])))
        goto words;
    idct4(s, 1);
    add_rows(dest, stride, s, 4, 4);
    return;
words:
    inv_trans_4x4_words(dest, stride, block);
}

/* A block with nothing but its DC: the same number is added to every pixel. */
static av_always_inline void add_dc(uint8_t *dest, ptrdiff_t stride, int dc, int w, int h)
{
    const vec_u8 up   = splat_byte(av_clip_uint8(dc));
    const vec_u8 down = splat_byte(av_clip_uint8(-dc));
#pragma GCC unroll 8
    for (int i = 0; i < h; i++) {
        const vec_u32 v = (vec_u32)vec_subs(vec_adds(vec_ld(0, dest), up), down);
        vec_ste(v, 0, (uint32_t *)dest);
        if (w == 8)
            vec_ste(v, 4, (uint32_t *)dest);
        dest += stride;
    }
}

static void vc1_inv_trans_8x8_dc_vmx128(uint8_t *dest, ptrdiff_t stride, int16_t *block)
{
    const int dc = (3 * block[0] + 1) >> 1;
    add_dc(dest, stride, (3 * dc + 16) >> 5, 8, 8);
}

static void vc1_inv_trans_8x4_dc_vmx128(uint8_t *dest, ptrdiff_t stride, int16_t *block)
{
    const int dc = (3 * block[0] + 1) >> 1;
    add_dc(dest, stride, (17 * dc + 64) >> 7, 8, 4);
}

static void vc1_inv_trans_4x8_dc_vmx128(uint8_t *dest, ptrdiff_t stride, int16_t *block)
{
    const int dc = (17 * block[0] + 4) >> 3;
    add_dc(dest, stride, (12 * dc + 64) >> 7, 4, 8);
}

static void vc1_inv_trans_4x4_dc_vmx128(uint8_t *dest, ptrdiff_t stride, int16_t *block)
{
    const int dc = (17 * block[0] + 4) >> 3;
    add_dc(dest, stride, (17 * dc + 64) >> 7, 4, 4);
}

av_cold void ff_vc1dsp_init_vmx128(VC1DSPContext *dsp)
{
    inv_trans_8x8_words = dsp->vc1_inv_trans_8x8;
    inv_trans_8x4_words = dsp->vc1_inv_trans_8x4;
    inv_trans_4x8_words = dsp->vc1_inv_trans_4x8;
    inv_trans_4x4_words = dsp->vc1_inv_trans_4x4;
    chroma_c[0]         = dsp->put_no_rnd_vc1_chroma_pixels_tab[0];
    chroma_c[1]         = dsp->avg_no_rnd_vc1_chroma_pixels_tab[0];

    dsp->vc1_inv_trans_8x8    = vc1_inv_trans_8x8_vmx128;
    dsp->vc1_inv_trans_8x4    = vc1_inv_trans_8x4_vmx128;
    dsp->vc1_inv_trans_4x8    = vc1_inv_trans_4x8_vmx128;
    dsp->vc1_inv_trans_4x4    = vc1_inv_trans_4x4_vmx128;
    dsp->vc1_inv_trans_8x8_dc = vc1_inv_trans_8x8_dc_vmx128;
    dsp->vc1_inv_trans_8x4_dc = vc1_inv_trans_8x4_dc_vmx128;
    dsp->vc1_inv_trans_4x8_dc = vc1_inv_trans_4x8_dc_vmx128;
    dsp->vc1_inv_trans_4x4_dc = vc1_inv_trans_4x4_dc_vmx128;

    dsp->vc1_v_loop_filter4  = vc1_v_loop_filter4_vmx128;
    dsp->vc1_v_loop_filter8  = vc1_v_loop_filter8_vmx128;
    dsp->vc1_v_loop_filter16 = vc1_v_loop_filter16_vmx128;
    dsp->vc1_h_loop_filter4  = vc1_h_loop_filter4_vmx128;
    dsp->vc1_h_loop_filter8  = vc1_h_loop_filter8_vmx128;
    dsp->vc1_h_loop_filter16 = vc1_h_loop_filter16_vmx128;

#define SET(h, v)                                                                \
    dsp->put_vc1_mspel_pixels_tab[0][h + 4 * v] = put_mspel16_mc ## h ## v ## _vmx128; \
    dsp->put_vc1_mspel_pixels_tab[1][h + 4 * v] = put_mspel8_mc  ## h ## v ## _vmx128; \
    dsp->avg_vc1_mspel_pixels_tab[0][h + 4 * v] = avg_mspel16_mc ## h ## v ## _vmx128; \
    dsp->avg_vc1_mspel_pixels_tab[1][h + 4 * v] = avg_mspel8_mc  ## h ## v ## _vmx128;
#define SET_ROW(v) SET(0, v) SET(1, v) SET(2, v) SET(3, v)
    SET_ROW(0) SET_ROW(1) SET_ROW(2) SET_ROW(3)

    dsp->put_no_rnd_vc1_chroma_pixels_tab[0] = put_no_rnd_chroma_mc8_vmx128;
    dsp->avg_no_rnd_vc1_chroma_pixels_tab[0] = avg_no_rnd_chroma_mc8_vmx128;
}

#endif /* HAVE_VMX128 */
