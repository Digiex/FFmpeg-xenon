/*
 * What the VMX128 DSP functions share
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

#ifndef AVCODEC_PPC_VMX128_H
#define AVCODEC_PPC_VMX128_H

#include <stdint.h>

#include "libavutil/attributes.h"

#if HAVE_VMX128

#include "libavutil/ppc/util_altivec.h"

#define SPLAT16(x) { x, x, x, x, x, x, x, x }

/* vec_splat(), which GCC may compile to a store, two copies by the integer unit
 * and a load, each waiting for the one before to reach the cache. */
#define SPLAT_BYTE(v, n)                                                         \
    ({ vec_u8 r_; __asm__ ("vspltb %0,%1,%2" : "=v" (r_) : "v" (v), "i" (n)); r_; })
#define SPLAT_HALF(v, n)                                                         \
    ({ vec_u16 r_; __asm__ ("vsplth %0,%1,%2" : "=v" (r_) : "v" (v), "i" (n)); r_; })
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

#endif /* HAVE_VMX128 */

#endif /* AVCODEC_PPC_VMX128_H */
