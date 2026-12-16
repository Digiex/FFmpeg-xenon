/*
 * Copyright (c) 2002 Brian Foley
 * Copyright (c) 2002 Dieter Shirley
 * Copyright (c) 2003-2004 Romain Dolbeau <romain@dolbeau.org>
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
#include "libavutil/ppc/cpu.h"
#include "libavutil/ppc/util_altivec.h"

#include "libavcodec/hpeldsp.h"

#include "hpeldsp_altivec.h"

#if HAVE_ALTIVEC
/* next one assumes that ((line_size % 16) == 0) */
void ff_put_pixels16_altivec(uint8_t *block, const uint8_t *pixels, ptrdiff_t line_size, int h)
{
    register vector unsigned char pixelsv1;
    register vector unsigned char pixelsv1B;
    register vector unsigned char pixelsv1C;
    register vector unsigned char pixelsv1D;

    int i;
    register ptrdiff_t line_size_2 = line_size * (1 << 1);
    register ptrdiff_t line_size_3 = line_size + line_size_2;
    register ptrdiff_t line_size_4 = line_size * (1 << 2);

// hand-unrolling the loop by 4 gains about 15%
// minimum execution time goes from 74 to 60 cycles
// it's faster than -funroll-loops, but using
// -funroll-loops w/ this is bad - 74 cycles again.
// all this is on a 7450, tuning for the 7450
    for (i = 0; i < h; i += 4) {
        pixelsv1  = unaligned_load( 0, pixels);
        pixelsv1B = unaligned_load(line_size, pixels);
        pixelsv1C = unaligned_load(line_size_2, pixels);
        pixelsv1D = unaligned_load(line_size_3, pixels);
        VEC_ST(pixelsv1, 0, (unsigned char*)block);
        VEC_ST(pixelsv1B, line_size, (unsigned char*)block);
        VEC_ST(pixelsv1C, line_size_2, (unsigned char*)block);
        VEC_ST(pixelsv1D, line_size_3, (unsigned char*)block);
        pixels+=line_size_4;
        block +=line_size_4;
    }
}

/* next one assumes that ((line_size % 16) == 0) */
#define op_avg(a,b)  a = ( ((a)|(b)) - ((((a)^(b))&0xFEFEFEFEUL)>>1) )
void ff_avg_pixels16_altivec(uint8_t *block, const uint8_t *pixels, ptrdiff_t line_size, int h)
{
    register vector unsigned char pixelsv, blockv;

    int i;
    for (i = 0; i < h; i++) {
        blockv = vec_ld(0, block);
        pixelsv = VEC_LD( 0, pixels);
        blockv = vec_avg(blockv,pixelsv);
        vec_st(blockv, 0, (unsigned char*)block);
        pixels+=line_size;
        block +=line_size;
    }
}

/* next one assumes that ((line_size % 8) == 0) */
static void avg_pixels8_altivec(uint8_t * block, const uint8_t * pixels, ptrdiff_t line_size, int h)
{
    register vector unsigned char pixelsv, blockv;
    int i;

   for (i = 0; i < h; i++) {
       /* block is 8 bytes-aligned, so we're either in the
          left block (16 bytes-aligned) or in the right block (not) */
       int rightside = ((unsigned long)block & 0x0000000F);

       blockv = vec_ld(0, block);
       pixelsv = VEC_LD( 0, pixels);

       if (rightside) {
           pixelsv = vec_perm(blockv, pixelsv, vcprm(0,1,s0,s1));
       } else {
           pixelsv = vec_perm(blockv, pixelsv, vcprm(s0,s1,2,3));
       }

       blockv = vec_avg(blockv, pixelsv);

       vec_st(blockv, 0, block);

       pixels += line_size;
       block += line_size;
   }
}

/* next one assumes that ((line_size % 8) == 0) */
static void put_pixels8_xy2_altivec(uint8_t *block, const uint8_t *pixels, ptrdiff_t line_size, int h)
{
    register int i;
    register vector unsigned char pixelsv1, pixelsv2, pixelsavg;
    register vector unsigned char blockv;
    register vector unsigned short pixelssum1, pixelssum2, temp3;
    register const vector unsigned char vczero = (const vector unsigned char)vec_splat_u8(0);
    register const vector unsigned short vctwo = (const vector unsigned short)vec_splat_u16(2);

    pixelsv1 = VEC_LD(0, pixels);
    pixelsv2 = VEC_LD(1, pixels);
    pixelsv1 = VEC_MERGEH(vczero, pixelsv1);
    pixelsv2 = VEC_MERGEH(vczero, pixelsv2);

    pixelssum1 = vec_add((vector unsigned short)pixelsv1,
                         (vector unsigned short)pixelsv2);
    pixelssum1 = vec_add(pixelssum1, vctwo);

    for (i = 0; i < h ; i++) {
        int rightside = ((unsigned long)block & 0x0000000F);
        blockv = vec_ld(0, block);

        pixelsv1 = unaligned_load(line_size, pixels);
        pixelsv2 = unaligned_load(line_size+1, pixels);
        pixelsv1 = VEC_MERGEH(vczero, pixelsv1);
        pixelsv2 = VEC_MERGEH(vczero, pixelsv2);
        pixelssum2 = vec_add((vector unsigned short)pixelsv1,
                             (vector unsigned short)pixelsv2);
        temp3 = vec_add(pixelssum1, pixelssum2);
        temp3 = vec_sra(temp3, vctwo);
        pixelssum1 = vec_add(pixelssum2, vctwo);
        pixelsavg = vec_packsu(temp3, (vector unsigned short) vczero);

        if (rightside) {
            blockv = vec_perm(blockv, pixelsavg, vcprm(0, 1, s0, s1));
        } else {
            blockv = vec_perm(blockv, pixelsavg, vcprm(s0, s1, 2, 3));
        }

        vec_st(blockv, 0, block);

        block += line_size;
        pixels += line_size;
    }
}

/* next one assumes that ((line_size % 8) == 0) */
static void put_no_rnd_pixels8_xy2_altivec(uint8_t *block, const uint8_t *pixels, ptrdiff_t line_size, int h)
{
    register int i;
    register vector unsigned char pixelsv1, pixelsv2, pixelsavg;
    register vector unsigned char blockv;
    register vector unsigned short pixelssum1, pixelssum2, temp3;
    register const vector unsigned char vczero = (const vector unsigned char)vec_splat_u8(0);
    register const vector unsigned short vcone = (const vector unsigned short)vec_splat_u16(1);
    register const vector unsigned short vctwo = (const vector unsigned short)vec_splat_u16(2);

    pixelsv1 = VEC_LD(0, pixels);
    pixelsv2 = VEC_LD(1, pixels);
    pixelsv1 = VEC_MERGEH(vczero, pixelsv1);
    pixelsv2 = VEC_MERGEH(vczero, pixelsv2);
    pixelssum1 = vec_add((vector unsigned short)pixelsv1,
                         (vector unsigned short)pixelsv2);
    pixelssum1 = vec_add(pixelssum1, vcone);

    for (i = 0; i < h ; i++) {
        int rightside = ((unsigned long)block & 0x0000000F);
        blockv = vec_ld(0, block);

        pixelsv1 = unaligned_load(line_size, pixels);
        pixelsv2 = unaligned_load(line_size+1, pixels);
        pixelsv1 = VEC_MERGEH(vczero, pixelsv1);
        pixelsv2 = VEC_MERGEH(vczero, pixelsv2);
        pixelssum2 = vec_add((vector unsigned short)pixelsv1,
                             (vector unsigned short)pixelsv2);
        temp3 = vec_add(pixelssum1, pixelssum2);
        temp3 = vec_sra(temp3, vctwo);
        pixelssum1 = vec_add(pixelssum2, vcone);
        pixelsavg = vec_packsu(temp3, (vector unsigned short) vczero);

        if (rightside) {
            blockv = vec_perm(blockv, pixelsavg, vcprm(0, 1, s0, s1));
        } else {
            blockv = vec_perm(blockv, pixelsavg, vcprm(s0, s1, 2, 3));
        }

        vec_st(blockv, 0, block);

        block += line_size;
        pixels += line_size;
    }
}

/* next one assumes that ((line_size % 16) == 0) */
static void put_pixels16_xy2_altivec(uint8_t * block, const uint8_t * pixels, ptrdiff_t line_size, int h)
{
    register int i;
    register vector unsigned char pixelsv1, pixelsv2, pixelsv3, pixelsv4;
    register vector unsigned char blockv;
    register vector unsigned short temp3, temp4,
        pixelssum1, pixelssum2, pixelssum3, pixelssum4;
    register const vector unsigned char vczero = (const vector unsigned char)vec_splat_u8(0);
    register const vector unsigned short vctwo = (const vector unsigned short)vec_splat_u16(2);

    pixelsv1 = VEC_LD(0, pixels);
    pixelsv2 = VEC_LD(1, pixels);
    pixelsv3 = VEC_MERGEL(vczero, pixelsv1);
    pixelsv4 = VEC_MERGEL(vczero, pixelsv2);
    pixelsv1 = VEC_MERGEH(vczero, pixelsv1);
    pixelsv2 = VEC_MERGEH(vczero, pixelsv2);
    pixelssum3 = vec_add((vector unsigned short)pixelsv3,
                         (vector unsigned short)pixelsv4);
    pixelssum3 = vec_add(pixelssum3, vctwo);
    pixelssum1 = vec_add((vector unsigned short)pixelsv1,
                         (vector unsigned short)pixelsv2);
    pixelssum1 = vec_add(pixelssum1, vctwo);

    for (i = 0; i < h ; i++) {
        blockv = vec_ld(0, block);

        pixelsv1 = unaligned_load(line_size, pixels);
        pixelsv2 = unaligned_load(line_size+1, pixels);

        pixelsv3 = VEC_MERGEL(vczero, pixelsv1);
        pixelsv4 = VEC_MERGEL(vczero, pixelsv2);
        pixelsv1 = VEC_MERGEH(vczero, pixelsv1);
        pixelsv2 = VEC_MERGEH(vczero, pixelsv2);
        pixelssum4 = vec_add((vector unsigned short)pixelsv3,
                             (vector unsigned short)pixelsv4);
        pixelssum2 = vec_add((vector unsigned short)pixelsv1,
                             (vector unsigned short)pixelsv2);
        temp4 = vec_add(pixelssum3, pixelssum4);
        temp4 = vec_sra(temp4, vctwo);
        temp3 = vec_add(pixelssum1, pixelssum2);
        temp3 = vec_sra(temp3, vctwo);

        pixelssum3 = vec_add(pixelssum4, vctwo);
        pixelssum1 = vec_add(pixelssum2, vctwo);

        blockv = vec_packsu(temp3, temp4);

        vec_st(blockv, 0, block);

        block += line_size;
        pixels += line_size;
    }
}

/* next one assumes that ((line_size % 16) == 0) */
static void put_no_rnd_pixels16_xy2_altivec(uint8_t * block, const uint8_t * pixels, ptrdiff_t line_size, int h)
{
    register int i;
    register vector unsigned char pixelsv1, pixelsv2, pixelsv3, pixelsv4;
    register vector unsigned char blockv;
    register vector unsigned short temp3, temp4,
        pixelssum1, pixelssum2, pixelssum3, pixelssum4;
    register const vector unsigned char vczero = (const vector unsigned char)vec_splat_u8(0);
    register const vector unsigned short vcone = (const vector unsigned short)vec_splat_u16(1);
    register const vector unsigned short vctwo = (const vector unsigned short)vec_splat_u16(2);

    pixelsv1 = VEC_LD(0, pixels);
    pixelsv2 = VEC_LD(1, pixels);
    pixelsv3 = VEC_MERGEL(vczero, pixelsv1);
    pixelsv4 = VEC_MERGEL(vczero, pixelsv2);
    pixelsv1 = VEC_MERGEH(vczero, pixelsv1);
    pixelsv2 = VEC_MERGEH(vczero, pixelsv2);
    pixelssum3 = vec_add((vector unsigned short)pixelsv3,
                         (vector unsigned short)pixelsv4);
    pixelssum3 = vec_add(pixelssum3, vcone);
    pixelssum1 = vec_add((vector unsigned short)pixelsv1,
                         (vector unsigned short)pixelsv2);
    pixelssum1 = vec_add(pixelssum1, vcone);

    for (i = 0; i < h ; i++) {
        pixelsv1 = unaligned_load(line_size, pixels);
        pixelsv2 = unaligned_load(line_size+1, pixels);

        pixelsv3 = VEC_MERGEL(vczero, pixelsv1);
        pixelsv4 = VEC_MERGEL(vczero, pixelsv2);
        pixelsv1 = VEC_MERGEH(vczero, pixelsv1);
        pixelsv2 = VEC_MERGEH(vczero, pixelsv2);
        pixelssum4 = vec_add((vector unsigned short)pixelsv3,
                             (vector unsigned short)pixelsv4);
        pixelssum2 = vec_add((vector unsigned short)pixelsv1,
                             (vector unsigned short)pixelsv2);
        temp4 = vec_add(pixelssum3, pixelssum4);
        temp4 = vec_sra(temp4, vctwo);
        temp3 = vec_add(pixelssum1, pixelssum2);
        temp3 = vec_sra(temp3, vctwo);

        pixelssum3 = vec_add(pixelssum4, vcone);
        pixelssum1 = vec_add(pixelssum2, vcone);

        blockv = vec_packsu(temp3, temp4);

        VEC_ST(blockv, 0, block);

        block += line_size;
        pixels += line_size;
    }
}

/* next one assumes that ((line_size % 8) == 0) */
static void avg_pixels8_xy2_altivec(uint8_t *block, const uint8_t *pixels, ptrdiff_t line_size, int h)
{
    register int i;
    register vector unsigned char pixelsv1, pixelsv2, pixelsavg;
    register vector unsigned char blockv, blocktemp;
    register vector unsigned short pixelssum1, pixelssum2, temp3;

    register const vector unsigned char vczero = (const vector unsigned char)
                                        vec_splat_u8(0);
    register const vector unsigned short vctwo = (const vector unsigned short)
                                        vec_splat_u16(2);

    pixelsv1 = VEC_LD(0, pixels);
    pixelsv2 = VEC_LD(1, pixels);
    pixelsv1 = VEC_MERGEH(vczero, pixelsv1);
    pixelsv2 = VEC_MERGEH(vczero, pixelsv2);
    pixelssum1 = vec_add((vector unsigned short)pixelsv1,
                         (vector unsigned short)pixelsv2);
    pixelssum1 = vec_add(pixelssum1, vctwo);

    for (i = 0; i < h ; i++) {
        int rightside = ((unsigned long)block & 0x0000000F);
        blockv = vec_ld(0, block);

        pixelsv1 = unaligned_load(line_size, pixels);
        pixelsv2 = unaligned_load(line_size+1, pixels);

        pixelsv1 = VEC_MERGEH(vczero, pixelsv1);
        pixelsv2 = VEC_MERGEH(vczero, pixelsv2);
        pixelssum2 = vec_add((vector unsigned short)pixelsv1,
                             (vector unsigned short)pixelsv2);
        temp3 = vec_add(pixelssum1, pixelssum2);
        temp3 = vec_sra(temp3, vctwo);
        pixelssum1 = vec_add(pixelssum2, vctwo);
        pixelsavg = vec_packsu(temp3, (vector unsigned short) vczero);

        if (rightside) {
            blocktemp = vec_perm(blockv, pixelsavg, vcprm(0, 1, s0, s1));
        } else {
            blocktemp = vec_perm(blockv, pixelsavg, vcprm(s0, s1, 2, 3));
        }

        blockv = vec_avg(blocktemp, blockv);
        vec_st(blockv, 0, block);

        block += line_size;
        pixels += line_size;
    }
}
#if HAVE_VMX128
/* The half-pel functions the code above leaves to C, for the Xbox 360's Xenon:
 * VC-1's and MPEG's motion compensation spends its time there. 16 or 8 pixels a
 * row, in bytes. With vec_avg() rounding up, the average of four is
 *   (a + b + c + d + 2) >> 2 == avg(p, q) - (((a ^ b) | (c ^ d)) & (p ^ q) & 1)
 * where p = avg(a, b) and q = avg(c, d). What rounds down (no_rnd) is the same
 * of the bytes' complements, complemented. */

static av_always_inline vec_u8 hpel_load(const uint8_t *p, int n)
{
    return vec_perm(vec_ld(0, p), vec_ld(n - 1, p), vec_lvsl(0, p));
}

static av_always_inline void hpel_mc(uint8_t *block, const uint8_t *pixels, ptrdiff_t line_size, int h,
                                     int w, int dx, int dy, int no_rnd, int avg)
{
    const vec_u8 one = vec_splat_u8(1);
    vec_u8 a, b, p, pe;     /* a row, the same a pixel on, their average, and where it was rounded */
#define ROW(p, pe)                                                               \
    do {                                                                         \
        const vec_u8 m = vec_lvsl(0, pixels);                                    \
        if (w == 16 && dx) {                                                     \
            const vec_u8 last = vec_ld(16, pixels);                              \
            a = vec_perm(vec_ld(0, pixels), vec_ld(15, pixels), m);              \
            b = vec_sld(a, vec_perm(last, last, m), 1);                          \
        } else {                                                                 \
            a = hpel_load(pixels, w + dx);                                       \
            b = dx ? vec_sld(a, a, 1) : a;                                       \
        }                                                                        \
        if (no_rnd) {                                                            \
            a = vec_nor(a, a);                                                   \
            b = vec_nor(b, b);                                                   \
        }                                                                        \
        p  = dx ? vec_avg(a, b) : a;                                             \
        pe = vec_xor(a, b);                                                      \
        pixels += line_size;                                                     \
    } while (0)

    if (dy)
        ROW(p, pe);
    for (int i = 0; i < h; i++) {
        vec_u8 q, qe, v;
        ROW(q, qe);
        if (dy) {
            v = vec_avg(p, q);
            if (dx)
                v = vec_sub(v, vec_and(vec_and(vec_or(pe, qe), vec_xor(p, q)), one));
            p  = q;
            pe = qe;
        } else {
            v = q;
        }
        if (no_rnd)
            v = vec_nor(v, v);
        if (w == 8)
            v = vec_sld(vec_sld(v, v, 8), v, 8);
        if (avg)
            v = vec_avg(vec_ld(0, block), v);
        if (w == 16) {
            vec_st(v, 0, block);
        } else {
            vec_ste((vec_u32)v, 0, (uint32_t *)block);
            vec_ste((vec_u32)v, 4, (uint32_t *)block);
        }
        block += line_size;
    }
#undef ROW
}

#define HPEL(name, w, dx, dy, no_rnd, avg)                                       \
static void name ## _vmx128(uint8_t *block, const uint8_t *pixels, ptrdiff_t line_size, int h) \
{                                                                                \
    hpel_mc(block, pixels, line_size, h, w, dx, dy, no_rnd, avg);                \
}

HPEL(put_pixels16_x2,         16, 1, 0, 0, 0)
HPEL(put_pixels16_y2,         16, 0, 1, 0, 0)
HPEL(put_pixels16_xy2,        16, 1, 1, 0, 0)
HPEL(avg_pixels16_x2,         16, 1, 0, 0, 1)
HPEL(avg_pixels16_y2,         16, 0, 1, 0, 1)
HPEL(avg_pixels16_xy2,        16, 1, 1, 0, 1)
HPEL(put_no_rnd_pixels16_x2,  16, 1, 0, 1, 0)
HPEL(put_no_rnd_pixels16_y2,  16, 0, 1, 1, 0)
HPEL(put_no_rnd_pixels16_xy2, 16, 1, 1, 1, 0)
HPEL(avg_no_rnd_pixels16_x2,  16, 1, 0, 1, 1)
HPEL(avg_no_rnd_pixels16_y2,  16, 0, 1, 1, 1)
HPEL(avg_no_rnd_pixels16_xy2, 16, 1, 1, 1, 1)
HPEL(put_pixels8,              8, 0, 0, 0, 0)
HPEL(put_pixels8_x2,           8, 1, 0, 0, 0)
HPEL(put_pixels8_y2,           8, 0, 1, 0, 0)
HPEL(put_pixels8_xy2,          8, 1, 1, 0, 0)
HPEL(avg_pixels8,              8, 0, 0, 0, 1)
HPEL(avg_pixels8_x2,           8, 1, 0, 0, 1)
HPEL(avg_pixels8_y2,           8, 0, 1, 0, 1)
HPEL(avg_pixels8_xy2,          8, 1, 1, 0, 1)
HPEL(put_no_rnd_pixels8_x2,    8, 1, 0, 1, 0)
HPEL(put_no_rnd_pixels8_y2,    8, 0, 1, 1, 0)
HPEL(put_no_rnd_pixels8_xy2,   8, 1, 1, 1, 0)
#endif /* HAVE_VMX128 */

#endif /* HAVE_ALTIVEC */

av_cold void ff_hpeldsp_init_ppc(HpelDSPContext *c, int flags)
{
#if HAVE_ALTIVEC
    if (!PPC_ALTIVEC(av_get_cpu_flags()))
        return;

    c->avg_pixels_tab[0][0]        = ff_avg_pixels16_altivec;
    c->avg_pixels_tab[1][0]        = avg_pixels8_altivec;
    c->avg_pixels_tab[1][3]        = avg_pixels8_xy2_altivec;

    c->put_pixels_tab[0][0]        = ff_put_pixels16_altivec;
    c->put_pixels_tab[1][3]        = put_pixels8_xy2_altivec;
    c->put_pixels_tab[0][3]        = put_pixels16_xy2_altivec;

    c->put_no_rnd_pixels_tab[0][0] = ff_put_pixels16_altivec;
    c->put_no_rnd_pixels_tab[1][3] = put_no_rnd_pixels8_xy2_altivec;
    c->put_no_rnd_pixels_tab[0][3] = put_no_rnd_pixels16_xy2_altivec;

#if HAVE_VMX128
    c->put_pixels_tab[0][1]        = put_pixels16_x2_vmx128;
    c->put_pixels_tab[0][2]        = put_pixels16_y2_vmx128;
    c->put_pixels_tab[0][3]        = put_pixels16_xy2_vmx128;
    c->put_pixels_tab[1][0]        = put_pixels8_vmx128;
    c->put_pixels_tab[1][1]        = put_pixels8_x2_vmx128;
    c->put_pixels_tab[1][2]        = put_pixels8_y2_vmx128;
    c->put_pixels_tab[1][3]        = put_pixels8_xy2_vmx128;
    c->avg_pixels_tab[0][1]        = avg_pixels16_x2_vmx128;
    c->avg_pixels_tab[0][2]        = avg_pixels16_y2_vmx128;
    c->avg_pixels_tab[0][3]        = avg_pixels16_xy2_vmx128;
    c->avg_pixels_tab[1][0]        = avg_pixels8_vmx128;
    c->avg_pixels_tab[1][1]        = avg_pixels8_x2_vmx128;
    c->avg_pixels_tab[1][2]        = avg_pixels8_y2_vmx128;
    c->avg_pixels_tab[1][3]        = avg_pixels8_xy2_vmx128;
    c->put_no_rnd_pixels_tab[0][1] = put_no_rnd_pixels16_x2_vmx128;
    c->put_no_rnd_pixels_tab[0][2] = put_no_rnd_pixels16_y2_vmx128;
    c->put_no_rnd_pixels_tab[0][3] = put_no_rnd_pixels16_xy2_vmx128;
    c->put_no_rnd_pixels_tab[1][0] = put_pixels8_vmx128;
    c->put_no_rnd_pixels_tab[1][1] = put_no_rnd_pixels8_x2_vmx128;
    c->put_no_rnd_pixels_tab[1][2] = put_no_rnd_pixels8_y2_vmx128;
    c->put_no_rnd_pixels_tab[1][3] = put_no_rnd_pixels8_xy2_vmx128;
    c->avg_no_rnd_pixels_tab[0]    = ff_avg_pixels16_altivec;
    c->avg_no_rnd_pixels_tab[1]    = avg_no_rnd_pixels16_x2_vmx128;
    c->avg_no_rnd_pixels_tab[2]    = avg_no_rnd_pixels16_y2_vmx128;
    c->avg_no_rnd_pixels_tab[3]    = avg_no_rnd_pixels16_xy2_vmx128;
#endif /* HAVE_VMX128 */
#endif /* HAVE_ALTIVEC */
}
