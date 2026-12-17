/*
 * VP8 DSP functions in VMX128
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
#include "libavcodec/vp8dsp.h"
#include "subpel_vmx128.h"
#include "vmx128.h"
#include "vp8dsp_vmx128.h"

#if HAVE_VMX128

/* Motion compensation: the six and four tap filters, and the bilinear ones,
 * as the middle taps of eight. */

DECLARE_ALIGNED(16, static float, epel)[7][8];
DECLARE_ALIGNED(16, static float, bilin)[8][8];

static const uint8_t subpel_filters[7][6] = {
    { 0,  6, 123,  12,  1, 0 },
    { 2, 11, 108,  36,  8, 1 },
    { 0,  9,  93,  50,  6, 0 },
    { 3, 16,  77,  77, 16, 3 },
    { 0,  6,  50,  93,  9, 0 },
    { 1,  8,  36, 108, 11, 2 },
    { 0,  1,  12, 123,  6, 0 },
};

static av_cold void init_filters(void)
{
    for (int i = 0; i < 7; i++) {
        static const int sign[6] = { 1, -1, 1, 1, -1, 1 };
        for (int k = 0; k < 6; k++)
            epel[i][1 + k] = sign[k] * subpel_filters[i][k] / 128.0f;
    }
    for (int i = 0; i < 8; i++) {
        bilin[i][3] = (8 - i) / 8.0f;
        bilin[i][4] = i / 8.0f;
    }
}

#define EPEL(size, th, tv)                                                                                 \
static void epel##size##_h##th##v##tv(uint8_t *dst, ptrdiff_t dst_stride, const uint8_t *src,              \
                                      ptrdiff_t src_stride, int height, int mx, int my)                    \
{                                                                                                          \
    subpel_mc(dst, dst_stride, src, src_stride, size, height, th ? epel[mx - 1] : NULL,                    \
              tv ? epel[my - 1] : NULL, 0, 0, th ? th : 2, tv ? tv : 2);                                   \
}
#define EPEL_SIZE(size)                                                                                    \
EPEL(size, 4, 0) EPEL(size, 6, 0) EPEL(size, 0, 4) EPEL(size, 0, 6)                                        \
EPEL(size, 4, 4) EPEL(size, 6, 4) EPEL(size, 4, 6) EPEL(size, 6, 6)
EPEL_SIZE(16)
EPEL_SIZE(8)
EPEL_SIZE(4)

#define BILIN(size)                                                                                        \
static void bilin##size##_h(uint8_t *dst, ptrdiff_t dst_stride, const uint8_t *src, ptrdiff_t src_stride,  \
                            int height, int mx, int my)                                                    \
{                                                                                                          \
    subpel_mc(dst, dst_stride, src, src_stride, size, height, bilin[mx], NULL, 0, 0, 2, 2);                \
}                                                                                                          \
static void bilin##size##_v(uint8_t *dst, ptrdiff_t dst_stride, const uint8_t *src, ptrdiff_t src_stride,  \
                            int height, int mx, int my)                                                    \
{                                                                                                          \
    subpel_mc(dst, dst_stride, src, src_stride, size, height, NULL, bilin[my], 0, 0, 2, 2);                \
}                                                                                                          \
static void bilin##size##_hv(uint8_t *dst, ptrdiff_t dst_stride, const uint8_t *src, ptrdiff_t src_stride, \
                             int height, int mx, int my)                                                   \
{                                                                                                          \
    subpel_mc(dst, dst_stride, src, src_stride, size, height, bilin[mx], bilin[my], 0, 0, 2, 2);           \
}
BILIN(16)
BILIN(8)
BILIN(4)

/* The inverse transform, in floats: (a * 35468) >> 16 and (a * 20091) >> 16
 * of 16-bit inputs, the constants taken as 128 * high + low, and the shift done
 * as 7 on the sum of the low products and 9 on that with the high ones. */

#define FLOATS(x) ((vec_f) { (x), (x), (x), (x) })

static av_always_inline vec_f mul16(vec_f a, int c)
{
    const int high = (c + 64) >> 7, low = c - high * 128;
    const vec_f l = vec_floor(vec_madd(a, FLOATS(low / 128.0f), (vec_f)vec_splat_u32(0)));
    return vec_floor(vec_madd(a, FLOATS(high / 512.0f), vec_madd(l, FLOATS(1 / 512.0f), (vec_f)vec_splat_u32(0))));
}

/* One dimension of the transform, 4 at once. */
static av_always_inline void idct4(vec_f o[4], const vec_f s[4])
{
    const vec_f t0 = vec_add(s[0], s[2]), t1 = vec_sub(s[0], s[2]);
    const vec_f t2 = vec_sub(mul16(s[1], 35468), vec_add(mul16(s[3], 20091), s[3]));
    const vec_f t3 = vec_add(vec_add(mul16(s[1], 20091), s[1]), mul16(s[3], 35468));
    o[0] = vec_add(t0, t3);
    o[1] = vec_add(t1, t2);
    o[2] = vec_sub(t1, t2);
    o[3] = vec_sub(t0, t3);
}

static av_always_inline void transpose4(vec_f d[4], const vec_f s[4])
{
    const vec_f ach = vec_mergeh(s[0], s[2]), acl = vec_mergel(s[0], s[2]);
    const vec_f bdh = vec_mergeh(s[1], s[3]), bdl = vec_mergel(s[1], s[3]);
    d[0] = vec_mergeh(ach, bdh);
    d[1] = vec_mergel(ach, bdh);
    d[2] = vec_mergeh(acl, bdl);
    d[3] = vec_mergel(acl, bdl);
}

static void idct_add(uint8_t *dst, int16_t block[16], ptrdiff_t stride)
{
    const vec_s16 a = vec_ld(0, block), b = vec_ld(16, block);
    vec_f s[4], t[4];

    s[0] = vec_ctf(vec_unpackh(a), 0);
    s[1] = vec_ctf(vec_unpackl(a), 0);
    s[2] = vec_ctf(vec_unpackh(b), 0);
    s[3] = vec_ctf(vec_unpackl(b), 0);
    vec_st(vec_splat_s16(0), 0, block);
    vec_st(vec_splat_s16(0), 16, block);
    /* The first pass keeps 16 bits, as the C one does. */
    idct4(t, s);
    for (int i = 0; i < 4; i++) {
        const vec_s32 w = vec_cts(t[i], 0);
        t[i] = vec_ctf(vec_unpackh(vec_packs(w, w)), 0);
    }
    transpose4(s, t);
    idct4(t, s);
    transpose4(s, t);
    {
        const vec_s32 four = vec_splat_s32(4);
        const vec_u32 three = vec_splat_u32(3);
#define OUT(x) vec_sra(vec_add(vec_cts(x, 0), four), three)
        const vec_s16 r01 = vec_packs(OUT(s[0]), OUT(s[1])), r23 = vec_packs(OUT(s[2]), OUT(s[3]));
#undef OUT
        const vec_s16 r[4] = { r01, vec_sld(r01, r01, 8), r23, vec_sld(r23, r23, 8) };
        for (int i = 0; i < 4; i++) {
            const vec_s16 d = (vec_s16)vec_perm(vec_ld(0, dst), vec_splat_u8(0), widener(dst));
            const vec_s16 x = vec_adds(d, r[i]);
            vec_ste(SPLAT_WORD(vec_packsu(x, x), 0), 0, (uint32_t *)dst);
            dst += stride;
        }
    }
}

/* The first coefficient of n blocks, side by side or two by two, alone. */
static av_always_inline void dc_add(uint8_t *dst, int16_t (*block)[16], ptrdiff_t stride, int n, int square)
{
    DECLARE_ALIGNED(16, int16_t, dc)[8];
    vec_s16 v, minus;
    vec_u8 up[2], down[2];

    for (int i = 0; i < n; i++) {
        const int d = (block[i][0] + 4) >> 3;
        block[i][0] = 0;
        dc[2 * i] = dc[2 * i + 1] = d;
    }
    v = vec_ld(0, dc);
    /* Each one 4 times, in its 4 bytes. */
    v = vec_perm(v, v, (vec_u8) { 0, 1, 0, 1, 0, 1, 0, 1, 4, 5, 4, 5, 4, 5, 4, 5 });
    minus = vec_sub(vec_splat_s16(0), v);
    up[0] = vec_packsu(v, v);
    down[0] = vec_packsu(minus, minus);
    if (n == 4) {
        vec_s16 w = vec_ld(0, dc);
        w = vec_perm(w, w, (vec_u8) { 8, 9, 8, 9, 8, 9, 8, 9, 12, 13, 12, 13, 12, 13, 12, 13 });
        minus = vec_sub(vec_splat_s16(0), w);
        if (square) {
            up[1] = vec_packsu(w, w);
            down[1] = vec_packsu(minus, minus);
        } else {
            up[0] = vec_packsu(v, w);
            down[0] = vec_packsu(vec_sub(vec_splat_s16(0), v), minus);
        }
    }
    for (int y = 0; y < (square ? 8 : 4); y++) {
        const int k = square && y >= 4;
        vec_u8 d = load(dst, square ? 8 : 16);
        d = vec_subs(vec_adds(d, up[k]), down[k]);
        if (square)
            d = vec_sld(vec_sld(d, d, 8), d, 8);
        store(dst, d, square ? 8 : 16);
        dst += stride;
    }
}

static void idct_dc_add(uint8_t *dst, int16_t block[16], ptrdiff_t stride)
{
    const int d = (block[0] + 4) >> 3;
    const vec_u8 up = splat_byte(av_clip_uint8(d)), down = splat_byte(av_clip_uint8(-d));
    block[0] = 0;
    for (int y = 0; y < 4; y++) {
        const vec_u8 v = vec_subs(vec_adds(vec_ld(0, dst), up), down);
        vec_ste(SPLAT_WORD(vec_perm(v, v, vec_lvsl(0, dst)), 0), 0, (uint32_t *)dst);
        dst += stride;
    }
}

static void idct_dc_add4y(uint8_t *dst, int16_t block[4][16], ptrdiff_t stride)
{
    dc_add(dst, block, stride, 4, 0);
}

static void idct_dc_add4uv(uint8_t *dst, int16_t block[4][16], ptrdiff_t stride)
{
    dc_add(dst, block, stride, 4, 1);
}

/* The loop filters, 16 pixels along the edge at a time: a 16-pixel edge of
 * luma, or 8 of each chroma plane side by side. */

static av_always_inline vec_u8 distance(vec_u8 a, vec_u8 b)
{
    return vec_or(vec_subs(a, b), vec_subs(b, a));
}

/* The mask of the pixels where a <= b. */
static av_always_inline vec_u8 at_most(vec_u8 a, vec_u8 b)
{
    return (vec_u8)vec_cmpeq(vec_subs(a, b), vec_splat_u8(0));
}

/* (w * k + 63) >> 7, of w from -128 to 127 and k 9, 18 or 27, in bytes. */
static av_always_inline vec_s8 tap(vec_s8 w, int k)
{
    const vec_s16 h = vec_unpackh(w), l = vec_unpackl(w), round = vec_splat_s16(-1);
    const vec_u16 seven = vec_splat_u16(7);
    vec_s16 a, b;
#define TIMES(x) (k == 9  ? vec_add(vec_sl(x, vec_splat_u16(3)), x) :                                       \
                  k == 18 ? vec_add(vec_sl(x, vec_splat_u16(4)), vec_add(x, x)) :                           \
                            vec_sub(vec_sl(x, vec_splat_u16(5)), vec_add(vec_sl(x, vec_splat_u16(2)), x)))
    a = TIMES(h);
    b = TIMES(l);
#undef TIMES
    /* + 63: + 64 - 1 */
    a = vec_sra(vec_add(vec_add(a, vec_sl(vec_splat_s16(1), vec_splat_u16(6))), round), seven);
    b = vec_sra(vec_add(vec_add(b, vec_sl(vec_splat_s16(1), vec_splat_u16(6))), round), seven);
    return vec_packs(a, b);
}

enum { SIMPLE, INNER, EDGE };

/* v[0] to v[7] are p3 to q3 (v[2] to v[5] for the simple filter). */
static av_always_inline int filter(vec_u8 v[8], vec_u8 E, vec_u8 I, vec_u8 H, const int type)
{
    const vec_u8 sign = vec_sl(vec_splat_u8(-1), vec_splat_u8(7)), one = vec_splat_u8(1);
    const vec_u8 p1 = v[2], p0 = v[3], q0 = v[4], q1 = v[5];
    const vec_s8 ps1 = (vec_s8)vec_xor(p1, sign), ps0 = (vec_s8)vec_xor(p0, sign);
    const vec_s8 qs0 = (vec_s8)vec_xor(q0, sign), qs1 = (vec_s8)vec_xor(q1, sign);
    const vec_u8 step = distance(p0, q0);
    vec_u8 mask = at_most(vec_adds(vec_adds(step, step), vec_sr(distance(p1, q1), one)), E), hev;
    vec_s8 d, c, a, f1, f2;

    if (type != SIMPLE) {
        const vec_u8 p3 = v[0], p2 = v[1], q2 = v[6], q3 = v[7];
        const vec_u8 near = vec_max(distance(p1, p0), distance(q1, q0));
        vec_u8 most = vec_max(vec_max(distance(p3, p2), distance(p2, p1)), vec_max(distance(q3, q2), distance(q2, q1)));
        mask = vec_and(mask, at_most(vec_max(most, near), I));
        hev = (vec_u8)vec_cmpgt(near, H);
    } else {
        hev = (vec_u8)vec_splat_s8(-1);
    }
    if (vec_all_eq(mask, vec_splat_u8(0)))
        return 0;

    d = vec_subs(qs0, ps0);
    c = vec_subs(ps1, qs1);
    if (type == INNER)
        c = vec_and(c, (vec_s8)hev);
    a = vec_adds(vec_adds(vec_adds(c, d), d), d);
    a = vec_and(a, (vec_s8)mask);

    if (type == EDGE) {
        /* Where the variance is high, the common filter; elsewhere, that of the
         * macroblock edge, from the same sum. */
        const vec_s8 common = vec_and(a, (vec_s8)hev), w = vec_andc(a, (vec_s8)hev);
        const vec_s8 a0 = tap(w, 27), a1 = tap(w, 18), a2 = tap(w, 9);
        const vec_u8 three = vec_splat_u8(3);
        f1 = vec_sra(vec_adds(common, vec_splat_s8(4)), three);
        f2 = vec_sra(vec_adds(common, vec_splat_s8(3)), three);
        v[3] = vec_xor((vec_u8)vec_adds(vec_adds(ps0, f2), a0), sign);
        v[4] = vec_xor((vec_u8)vec_subs(vec_subs(qs0, f1), a0), sign);
        v[2] = vec_xor((vec_u8)vec_adds(ps1, a1), sign);
        v[5] = vec_xor((vec_u8)vec_subs(qs1, a1), sign);
        v[1] = vec_xor((vec_u8)vec_adds((vec_s8)vec_xor(v[1], sign), a2), sign);
        v[6] = vec_xor((vec_u8)vec_subs((vec_s8)vec_xor(v[6], sign), a2), sign);
        return 3;
    }

    {
        const vec_u8 three = vec_splat_u8(3);
        f1 = vec_sra(vec_adds(a, vec_splat_s8(4)), three);
        f2 = vec_sra(vec_adds(a, vec_splat_s8(3)), three);
        v[3] = vec_xor((vec_u8)vec_adds(ps0, f2), sign);
        v[4] = vec_xor((vec_u8)vec_subs(qs0, f1), sign);
        if (type == SIMPLE)
            return 1;
        a = vec_andc(vec_sra(vec_add(f1, (vec_s8)one), one), (vec_s8)hev);
        v[2] = vec_xor((vec_u8)vec_adds(ps1, a), sign);
        v[5] = vec_xor((vec_u8)vec_subs(qs1, a), sign);
        return 2;
    }
}

/* 16 pixels across: 16 of one row at a, or 8 at a and 8 at b. */
static av_always_inline vec_u8 load_row(const uint8_t *a, const uint8_t *b)
{
    if (!b)
        return vec_ld(0, a);
    return vec_sld(vec_sld(load(a, 8), load(a, 8), 8), load(b, 8), 8);
}

static av_always_inline void store_row(uint8_t *a, uint8_t *b, vec_u8 v)
{
    if (!b) {
        vec_st(v, 0, a);
    } else {
        store(a, vec_sld(vec_sld(v, v, 8), v, 8), 8);
        store(b, vec_sld(v, vec_sld(v, v, 8), 8), 8);
    }
}

/* An edge between rows; with b, of chroma, a's 8 pixels then b's. */
static av_always_inline void lf_v(uint8_t *a, uint8_t *b, ptrdiff_t stride, vec_u8 E, vec_u8 I, vec_u8 H,
                                  const int type)
{
    const int side = type == SIMPLE ? 2 : 4;
    vec_u8 v[8];
    int changed;

    for (int i = -side; i < side; i++)
        v[4 + i] = load_row(a + i * stride, b ? b + i * stride : NULL);
    changed = filter(v, E, I, H, type);
    for (int i = 0; i < changed; i++) {
        store_row(a - (i + 1) * stride, b ? b - (i + 1) * stride : NULL, v[3 - i]);
        store_row(a + i * stride, b ? b + i * stride : NULL, v[4 + i]);
    }
}

/* The merges that make 16 rows of 8 pixels 8 columns of 16, or back. */
static av_always_inline void merges(vec_u8 v[8])
{
    for (int s = 0; s < 3; s++) {
        vec_u8 t[8];
        for (int i = 0; i < 4; i++) {
            t[2 * i]     = vec_mergeh(v[i], v[i + 4]);
            t[2 * i + 1] = vec_mergel(v[i], v[i + 4]);
        }
        for (int i = 0; i < 8; i++)
            v[i] = t[i];
    }
}

/* An edge between columns: 16 rows of a, or 8 of a then 8 of b. */
static av_always_inline void lf_h(uint8_t *a, uint8_t *b, ptrdiff_t stride, vec_u8 E, vec_u8 I, vec_u8 H,
                                  const int type)
{
    uint8_t *second = b ? b : a + 8 * stride;
    vec_u8 v[8];
    int changed;

    for (int i = 0; i < 8; i++)
        v[i] = vec_mergeh(load(a - 4 + i * stride, 8), load(second - 4 + i * stride, 8));
    merges(v);
    changed = filter(v, E, I, H, type);
    if (!changed)
        return;
    merges(v);
    for (int i = 0; i < 16; i += 2) {
        uint8_t *const p = (i < 8 ? a : second) - 4 + (i & 7) * stride;
        const vec_u8 w = v[i / 2];
        vec_ste(SPLAT_WORD(w, 0), 0, (uint32_t *)p);
        vec_ste(SPLAT_WORD(w, 1), 4, (uint32_t *)p);
        vec_ste(SPLAT_WORD(w, 2), 0, (uint32_t *)(p + stride));
        vec_ste(SPLAT_WORD(w, 3), 4, (uint32_t *)(p + stride));
    }
}

#define LF(name, type)                                                                                     \
static void v_loop_filter16y##name(uint8_t *dst, ptrdiff_t stride, int E, int I, int H)                    \
{                                                                                                          \
    lf_v(dst, NULL, stride, splat_byte(E), splat_byte(I), splat_byte(H), type);                            \
}                                                                                                          \
static void h_loop_filter16y##name(uint8_t *dst, ptrdiff_t stride, int E, int I, int H)                    \
{                                                                                                          \
    lf_h(dst, NULL, stride, splat_byte(E), splat_byte(I), splat_byte(H), type);                            \
}                                                                                                          \
static void v_loop_filter8uv##name(uint8_t *u, uint8_t *v, ptrdiff_t stride, int E, int I, int H)          \
{                                                                                                          \
    lf_v(u, v, stride, splat_byte(E), splat_byte(I), splat_byte(H), type);                                 \
}                                                                                                          \
static void h_loop_filter8uv##name(uint8_t *u, uint8_t *v, ptrdiff_t stride, int E, int I, int H)          \
{                                                                                                          \
    lf_h(u, v, stride, splat_byte(E), splat_byte(I), splat_byte(H), type);                                 \
}
LF(, EDGE)
LF(_inner, INNER)

static void v_loop_filter_simple(uint8_t *dst, ptrdiff_t stride, int flim)
{
    const vec_u8 e = splat_byte(flim);
    lf_v(dst, NULL, stride, e, e, e, SIMPLE);
}

static void h_loop_filter_simple(uint8_t *dst, ptrdiff_t stride, int flim)
{
    const vec_u8 e = splat_byte(flim);
    lf_h(dst, NULL, stride, e, e, e, SIMPLE);
}

av_cold void ff_vp78dsp_init_vmx128(VP8DSPContext *c)
{
    init_filters();

#define EPEL_SET(i, size)                                                                                  \
    c->put_vp8_epel_pixels_tab[i][0][1] = epel##size##_h4v0;                                               \
    c->put_vp8_epel_pixels_tab[i][0][2] = epel##size##_h6v0;                                               \
    c->put_vp8_epel_pixels_tab[i][1][0] = epel##size##_h0v4;                                               \
    c->put_vp8_epel_pixels_tab[i][2][0] = epel##size##_h0v6;                                               \
    c->put_vp8_epel_pixels_tab[i][1][1] = epel##size##_h4v4;                                               \
    c->put_vp8_epel_pixels_tab[i][1][2] = epel##size##_h6v4;                                               \
    c->put_vp8_epel_pixels_tab[i][2][1] = epel##size##_h4v6;                                               \
    c->put_vp8_epel_pixels_tab[i][2][2] = epel##size##_h6v6;                                               \
    c->put_vp8_bilinear_pixels_tab[i][0][1] = bilin##size##_h;                                             \
    c->put_vp8_bilinear_pixels_tab[i][0][2] = bilin##size##_h;                                             \
    c->put_vp8_bilinear_pixels_tab[i][1][0] = bilin##size##_v;                                             \
    c->put_vp8_bilinear_pixels_tab[i][2][0] = bilin##size##_v;                                             \
    c->put_vp8_bilinear_pixels_tab[i][1][1] = bilin##size##_hv;                                            \
    c->put_vp8_bilinear_pixels_tab[i][1][2] = bilin##size##_hv;                                            \
    c->put_vp8_bilinear_pixels_tab[i][2][1] = bilin##size##_hv;                                            \
    c->put_vp8_bilinear_pixels_tab[i][2][2] = bilin##size##_hv;
    EPEL_SET(0, 16)
    /* The C functions have no 4-tap ones 16 wide. */
    c->put_vp8_epel_pixels_tab[0][0][1] = c->put_vp8_epel_pixels_tab[0][1][0] = NULL;
    c->put_vp8_epel_pixels_tab[0][1][1] = c->put_vp8_epel_pixels_tab[0][1][2] = NULL;
    c->put_vp8_epel_pixels_tab[0][2][1] = NULL;
    EPEL_SET(1, 8)
    EPEL_SET(2, 4)
}

av_cold void ff_vp8dsp_init_vmx128(VP8DSPContext *c)
{
    c->vp8_idct_add       = idct_add;
    c->vp8_idct_dc_add    = idct_dc_add;
    c->vp8_idct_dc_add4y  = idct_dc_add4y;
    c->vp8_idct_dc_add4uv = idct_dc_add4uv;

    c->vp8_v_loop_filter16y = v_loop_filter16y;
    c->vp8_h_loop_filter16y = h_loop_filter16y;
    c->vp8_v_loop_filter8uv = v_loop_filter8uv;
    c->vp8_h_loop_filter8uv = h_loop_filter8uv;
    c->vp8_v_loop_filter16y_inner = v_loop_filter16y_inner;
    c->vp8_h_loop_filter16y_inner = h_loop_filter16y_inner;
    c->vp8_v_loop_filter8uv_inner = v_loop_filter8uv_inner;
    c->vp8_h_loop_filter8uv_inner = h_loop_filter8uv_inner;
    c->vp8_v_loop_filter_simple = v_loop_filter_simple;
    c->vp8_h_loop_filter_simple = h_loop_filter_simple;
}

#endif /* HAVE_VMX128 */
