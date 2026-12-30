/*
 * WMV 8's motion filters for Xenon's VMX128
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

#include "idctdsp_vmx128.h"
#include "vmx128.h"

#if HAVE_VMX128

/* (9 * (b + c) - (a + d) + 8) >> 4, for the first 8 pixels of each */
static av_always_inline vec_u8 half_pel(vec_u8 a, vec_u8 b, vec_u8 c, vec_u8 d)
{
    const vec_s16 near  = vec_add(wide_h(b), wide_h(c)), far = vec_add(wide_h(a), wide_h(d));
    const vec_s16 nine  = vec_add(vec_sl(near, vec_splat_u16(3)), near);
    const vec_s16 sum   = vec_sra(vec_add(vec_sub(nine, far), vec_splat_s16(8)), vec_splat_u16(4));

    return vec_packsu(sum, sum);
}

/* r is a row from a pixel to the left on */
static av_always_inline vec_u8 half_pel_h(vec_u8 r)
{
    return half_pel(r, vec_sld(r, r, 1), vec_sld(r, r, 2), vec_sld(r, r, 3));
}

/* The first 8 bytes in both halves, as store() wants them */
static av_always_inline vec_u8 twice(vec_u8 v)
{
    return vec_sld(vec_sld(v, v, 8), v, 8);
}

/* x and y in quarter pixels. Only the half-pixel positions are filtered; a
 * quarter in x is the average of its neighbours. */
static av_always_inline void mspel(uint8_t *dst, const uint8_t *src, ptrdiff_t stride, int x, int y)
{
    vec_u8 a, b, c, a_h, b_h, c_h;

    if (!y) {
        for (int i = 0; i < 8; i++) {
            const vec_u8 r = load(src - 1, 11);
            vec_u8 v = half_pel_h(r);

            if (x == 1)
                v = twice(vec_avg(v, vec_sld(r, r, 1)));
            else if (x == 3)
                v = twice(vec_avg(v, vec_sld(r, r, 2)));
            store(dst, v, 8);
            src += stride;
            dst += stride;
        }
        return;
    }
    src -= stride + 1;
    a   = load(src, 11);
    b   = load(src + stride, 11);
    c   = load(src + 2 * stride, 11);
    a_h = half_pel_h(a);
    b_h = half_pel_h(b);
    c_h = half_pel_h(c);
    src += 3 * stride;
    for (int i = 0; i < 8; i++) {
        const vec_u8 d   = load(src, 11);
        const vec_u8 d_h = half_pel_h(d);
        vec_u8 v;

        if (x == 0)
            v = half_pel(vec_sld(a, a, 1), vec_sld(b, b, 1), vec_sld(c, c, 1), vec_sld(d, d, 1));
        else
            v = half_pel(a_h, b_h, c_h, d_h);
        if (x == 1)
            v = vec_avg(v, half_pel(vec_sld(a, a, 1), vec_sld(b, b, 1), vec_sld(c, c, 1), vec_sld(d, d, 1)));
        else if (x == 3)
            v = vec_avg(v, half_pel(vec_sld(a, a, 2), vec_sld(b, b, 2), vec_sld(c, c, 2), vec_sld(d, d, 2)));
        store(dst, v, 8);
        a   = b;
        b   = c;
        c   = d;
        a_h = b_h;
        b_h = c_h;
        c_h = d_h;
        src += stride;
        dst += stride;
    }
}

#define MSPEL(x, y)                                                            \
static void put_mspel8_mc ## x ## y ## _vmx128(uint8_t *dst, const uint8_t *src, \
                                               ptrdiff_t stride)               \
{                                                                              \
    mspel(dst, src, stride, x, y);                                             \
}

MSPEL(1, 0)
MSPEL(2, 0)
MSPEL(3, 0)
MSPEL(0, 2)
MSPEL(1, 2)
MSPEL(2, 2)
MSPEL(3, 2)

av_cold void ff_wmv2_mspel_init_vmx128(void (*tab[8])(uint8_t *dst, const uint8_t *src, ptrdiff_t stride))
{
    tab[1] = put_mspel8_mc10_vmx128;
    tab[2] = put_mspel8_mc20_vmx128;
    tab[3] = put_mspel8_mc30_vmx128;
    tab[4] = put_mspel8_mc02_vmx128;
    tab[5] = put_mspel8_mc12_vmx128;
    tab[6] = put_mspel8_mc22_vmx128;
    tab[7] = put_mspel8_mc32_vmx128;
}

#endif /* HAVE_VMX128 */
