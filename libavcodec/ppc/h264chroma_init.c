/*
 * Copyright (c) 2004 Romain Dolbeau <romain@dolbeau.org>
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
#include "libavutil/cpu.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/ppc/cpu.h"
#include "libavutil/ppc/util_altivec.h"

#include "libavcodec/h264chroma.h"

/* VMX128 (Xenon) lacks the integer vector multiplies this code uses. */
#if HAVE_ALTIVEC && !HAVE_VMX128
#define PUT_OP_U8_ALTIVEC(d, s, dst) d = s
#define AVG_OP_U8_ALTIVEC(d, s, dst) d = vec_avg(dst, s)

#define OP_U8_ALTIVEC                          PUT_OP_U8_ALTIVEC
#define PREFIX_h264_chroma_mc8_altivec         put_h264_chroma_mc8_altivec
#define PREFIX_h264_chroma_mc8_num             altivec_put_h264_chroma_mc8_num
#include "h264chroma_template.c"
#undef OP_U8_ALTIVEC
#undef PREFIX_h264_chroma_mc8_altivec
#undef PREFIX_h264_chroma_mc8_num

#define OP_U8_ALTIVEC                          AVG_OP_U8_ALTIVEC
#define PREFIX_h264_chroma_mc8_altivec         avg_h264_chroma_mc8_altivec
#define PREFIX_h264_chroma_mc8_num             altivec_avg_h264_chroma_mc8_num
#include "h264chroma_template.c"
#undef OP_U8_ALTIVEC
#undef PREFIX_h264_chroma_mc8_altivec
#undef PREFIX_h264_chroma_mc8_num
#endif /* HAVE_ALTIVEC && !HAVE_VMX128 */

#if HAVE_VMX128
/* The chroma filter on VMX128 (Xenon), which lacks the integer vector multiplies FFmpeg's AltiVec version uses, 8 or
 * 4 pixels a row in halfwords. The C filter's A*s00 + B*s01 + C*s10 + D*s11, with A = (8-x)(8-y), B = x(8-y),
 * C = (8-x)y and D = xy, is the same sum as (8-y)*H0 + y*H1, where each row's H = (8-x)*s0 + x*s1 = 8*s0 + x*(s1-s0):
 * a multiple by 8 and by x or y (0 to 7), which are shifts and the masks of x's and y's bits. None of the partial sums
 * leaves 16 bits (the whole is at most 64*255), so the results are the C filter's, bit for bit. A destination not
 * 4-byte aligned goes to the C functions. */

static h264_chroma_mc_func chroma_c[2][2];  /* [put, avg][mc8, mc4] */

static av_always_inline vec_u8 c8_load(const uint8_t *p)
{
    return vec_perm(vec_ld(0, p), vec_ld(15, p), vec_lvsl(0, p));
}

static av_always_inline vec_s16 c8_wide(vec_u8 v)
{
    return (vec_s16)vec_mergeh(vec_splat_u8(0), v);
}

/* A mask of all ones where n has bit b. */
static av_always_inline vec_s16 c8_bit(int n, int b)
{
    return (n >> b) & 1 ? vec_splat_s16(-1) : vec_splat_s16(0);
}

/* 8*a + n*(b - a), n from 0 to 7, its bits' masks in m1, m2 and m4. */
static av_always_inline vec_s16 c8_lerp(vec_s16 a, vec_s16 b, vec_s16 m1, vec_s16 m2, vec_s16 m4)
{
    const vec_s16 d = vec_sub(b, a);
    const vec_s16 nd = vec_add(vec_add(vec_and(d, m1), vec_and(vec_sl(d, vec_splat_u16(1)), m2)),
                               vec_and(vec_sl(d, vec_splat_u16(2)), m4));
    return vec_add(vec_sl(a, vec_splat_u16(3)), nd);
}

/* A row's horizontal pass: H for the 8 pixels from src. */
static av_always_inline vec_s16 c8_row(const uint8_t *src, vec_s16 x1, vec_s16 x2, vec_s16 x4)
{
    const vec_u8 v = c8_load(src);
    return c8_lerp(c8_wide(v), c8_wide(vec_sld(v, v, 1)), x1, x2, x4);
}

static av_always_inline void c8_store8(uint8_t *p, vec_u8 v)
{
    const vec_u32 w = (vec_u32)vec_perm(v, v, vec_lvsr(0, p));
    vec_ste(w, 0, (uint32_t *)p);
    vec_ste(w, 4, (uint32_t *)p);
}

static av_always_inline void c8_store4(uint8_t *p, vec_u8 v)
{
    const vec_u32 w = (vec_u32)vec_perm(v, v, vec_lvsr(0, p));
    vec_ste(w, 0, (uint32_t *)p);
}

static av_always_inline void chroma_mc(uint8_t *dst, const uint8_t *src, ptrdiff_t stride, int h, int x, int y,
                                       int width, int avg)
{
    const vec_s16 x1 = c8_bit(x, 0), x2 = c8_bit(x, 1), x4 = c8_bit(x, 2);
    const vec_s16 y1 = c8_bit(y, 0), y2 = c8_bit(y, 1), y4 = c8_bit(y, 2);
    const vec_s16 v32 = vec_sl(vec_splat_s16(1), vec_splat_u16(5));
    const vec_u16 v6 = vec_splat_u16(6);
    vec_s16 above = c8_row(src, x1, x2, x4);
    for (int i = 0; i < h; i++) {
        src += stride;
        const vec_s16 below = c8_row(src, x1, x2, x4);
        const vec_s16 sum = c8_lerp(above, below, y1, y2, y4);
        const vec_s16 r = vec_sra(vec_add(sum, v32), v6);
        vec_u8 out = vec_packsu(r, r);
        if (avg)
            out = vec_avg(c8_load(dst), out);
        if (width == 8)
            c8_store8(dst, out);
        else
            c8_store4(dst, out);
        above = below;
        dst += stride;
    }
}

static void put_h264_chroma_mc8_vmx128(uint8_t *dst, const uint8_t *src, ptrdiff_t stride, int h, int x, int y)
{
    if ((uintptr_t)dst & 3)
        chroma_c[0][0](dst, src, stride, h, x, y);
    else
        chroma_mc(dst, src, stride, h, x, y, 8, 0);
}

static void avg_h264_chroma_mc8_vmx128(uint8_t *dst, const uint8_t *src, ptrdiff_t stride, int h, int x, int y)
{
    if ((uintptr_t)dst & 3)
        chroma_c[1][0](dst, src, stride, h, x, y);
    else
        chroma_mc(dst, src, stride, h, x, y, 8, 1);
}

static void put_h264_chroma_mc4_vmx128(uint8_t *dst, const uint8_t *src, ptrdiff_t stride, int h, int x, int y)
{
    if ((uintptr_t)dst & 3)
        chroma_c[0][1](dst, src, stride, h, x, y);
    else
        chroma_mc(dst, src, stride, h, x, y, 4, 0);
}

static void avg_h264_chroma_mc4_vmx128(uint8_t *dst, const uint8_t *src, ptrdiff_t stride, int h, int x, int y)
{
    if ((uintptr_t)dst & 3)
        chroma_c[1][1](dst, src, stride, h, x, y);
    else
        chroma_mc(dst, src, stride, h, x, y, 4, 1);
}
#endif /* HAVE_VMX128 */

av_cold void ff_h264chroma_init_ppc(H264ChromaContext *c, int bit_depth)
{
#if HAVE_ALTIVEC && !HAVE_VMX128
    const int high_bit_depth = bit_depth > 8;

    if (!PPC_ALTIVEC(av_get_cpu_flags()))
        return;

    if (!high_bit_depth) {
        c->put_h264_chroma_pixels_tab[0] = put_h264_chroma_mc8_altivec;
        c->avg_h264_chroma_pixels_tab[0] = avg_h264_chroma_mc8_altivec;
    }
#endif /* HAVE_ALTIVEC && !HAVE_VMX128 */
#if HAVE_VMX128
    if (bit_depth <= 8 && PPC_ALTIVEC(av_get_cpu_flags())) {
        chroma_c[0][0] = c->put_h264_chroma_pixels_tab[0];
        chroma_c[0][1] = c->put_h264_chroma_pixels_tab[1];
        chroma_c[1][0] = c->avg_h264_chroma_pixels_tab[0];
        chroma_c[1][1] = c->avg_h264_chroma_pixels_tab[1];
        c->put_h264_chroma_pixels_tab[0] = put_h264_chroma_mc8_vmx128;
        c->put_h264_chroma_pixels_tab[1] = put_h264_chroma_mc4_vmx128;
        c->avg_h264_chroma_pixels_tab[0] = avg_h264_chroma_mc8_vmx128;
        c->avg_h264_chroma_pixels_tab[1] = avg_h264_chroma_mc4_vmx128;
    }
#endif /* HAVE_VMX128 */
}
