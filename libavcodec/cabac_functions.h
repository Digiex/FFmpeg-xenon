/*
 * H.26L/H.264/AVC/JVT/14496-10/... encoder/decoder
 * Copyright (c) 2003 Michael Niedermayer <michaelni@gmx.at>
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
 * Context Adaptive Binary Arithmetic Coder inline functions
 */

#ifndef AVCODEC_CABAC_FUNCTIONS_H
#define AVCODEC_CABAC_FUNCTIONS_H

#include <stddef.h>
#include <stdint.h>

#include "libavutil/attributes.h"
#include "libavutil/intmath.h"
#include "libavutil/intreadwrite.h"
#include "cabac.h"
#include "config.h"

#ifndef UNCHECKED_BITSTREAM_READER
#define UNCHECKED_BITSTREAM_READER !CONFIG_SAFE_BITSTREAM_READER
#endif

#if ARCH_AARCH64 && !CABAC_WINDOW
#   include "aarch64/cabac.h"
#endif
#if ARCH_ARM && !CABAC_WINDOW
#   include "arm/cabac.h"
#endif
#if ARCH_X86 && !CABAC_WINDOW
#   include "x86/cabac.h"
#endif
#if ARCH_MIPS && !CABAC_WINDOW
#   include "mips/cabac.h"
#endif
#if ARCH_LOONGARCH64 && !CABAC_WINDOW
#   include "loongarch/cabac.h"
#endif

static const uint8_t * const ff_h264_norm_shift = ff_h264_cabac_tables + H264_NORM_SHIFT_OFFSET;
static const uint8_t * const ff_h264_lps_range = ff_h264_cabac_tables + H264_LPS_RANGE_OFFSET;
static const uint8_t * const ff_h264_mlps_state = ff_h264_cabac_tables + H264_MLPS_STATE_OFFSET;
static const uint8_t * const ff_h264_last_coeff_flag_offset_8x8 = ff_h264_cabac_tables + H264_LAST_COEFF_FLAG_OFFSET_8x8_OFFSET;

#if CABAC_WINDOW
/* The engine for Xenon. The offset is the top 9 bits of a 63-bit window, compared with range << 54: the window's top bit
 * stays clear, so the sign of one subtraction decides a bin. An MPS, the usual case, takes one table load and shifts by
 * 0 or 1, which an addition does; only an LPS shifts by a register. The context is read into locals and written back at
 * the end, so neither the state's store (a uint8_t, which may alias anything) nor anything else makes the compiler
 * store the context and load it straight back within a bin.
 *
 * Between two calls bits is at least CABAC_WINDOW_MIN: a bypass bin compares 10 bits. */
#define CABAC_WINDOW_MIN 10
/* How far bytestream goes past bytestream_end, for the decoders to notice: a refill reads up to 8 bytes from there,
 * within AV_INPUT_BUFFER_PADDING_SIZE. */
#define CABAC_WINDOW_OVERREAD 16

#if AV_GCC_VERSION_AT_LEAST(3, 4) || defined(__clang__)
#define CABAC_LIKELY(x) __builtin_expect(!!(x), 1)
#else
#define CABAC_LIKELY(x) (x)
#endif

/** Fills the window up to 56 bits or more. bits must be 62 or less. */
static av_always_inline void cabac_window_refill(CABACContext *c)
{
    const int bits  = c->bits;
    const int bytes = (63 - bits) >> 3;

    c->window |= AV_RB64(c->bytestream) >> (bits + 1);
    c->bits    = bits + bytes * 8;
    if (c->bytestream < c->bytestream_end + CABAC_WINDOW_OVERREAD)
        c->bytestream += bytes;
}

static av_always_inline int get_cabac_inline(CABACContext *c, uint8_t *const state)
{
    const unsigned s     = *state;
    const unsigned range = c->range;
    const uint32_t entry = ff_cabac_window_table[((range & 0xC0) << 1) + s];
    const unsigned mps   = range - (entry >> 24);
    const uint64_t window = c->window;
    const int64_t  rest  = window - ((uint64_t)mps << 54);
    int bits = c->bits;
    int bit;

    if (CABAC_LIKELY(rest < 0)) {
        const int once = (int)(mps - 256) >> 31;    // -1 when the range is below 256

        *state    = entry & 127;
        c->range  = mps + (mps & once);
        c->window = window + (window & (int64_t)once);
        bits     += once;
        bit       = s & 1;
    } else {
        const int shift = (entry >> 21) & 7;

        *state    = (entry >> 7) & 127;
        c->range  = 256 | ((entry >> 13) & 0xFE);
        c->window = (uint64_t)rest << shift;
        bits     -= shift;
        bit       = ~s & 1;
    }
    c->bits = bits;
    if (!CABAC_LIKELY(bits >= CABAC_WINDOW_MIN))
        cabac_window_refill(c);
    return bit;
}
#define get_cabac_inline get_cabac_inline

/** -1 for a 0 and 0 for a 1, as the sign of the comparison has it. */
static av_always_inline int cabac_window_bypass(CABACContext *c)
{
    const uint64_t half = (uint64_t)(unsigned)c->range << 53;
    const int64_t  rest = c->window - half;
    const int64_t  mask = rest >> 63;

    c->window = (uint64_t)(rest + (half & mask)) << 1;
    if (!CABAC_LIKELY(--c->bits >= CABAC_WINDOW_MIN))
        cabac_window_refill(c);
    return (int)mask;
}

av_unused static av_always_inline int get_cabac_bypass(CABACContext *c)
{
    return cabac_window_bypass(c) + 1;
}
#define get_cabac_bypass get_cabac_bypass

static av_always_inline int get_cabac_bypass_sign(CABACContext *c, int val)
{
    const int mask = cabac_window_bypass(c);
    return (val ^ mask) - mask;
}
#define get_cabac_bypass_sign get_cabac_bypass_sign

/** Reads n bypass bins, the first one in the highest bit. n is 1 to 32. */
av_unused static av_always_inline unsigned get_cabac_bypass_bits(CABACContext *c, int n)
{
    const uint64_t half = (uint64_t)(unsigned)c->range << 53;
    uint64_t window;
    unsigned value = 0;

    if (!CABAC_LIKELY(c->bits >= CABAC_WINDOW_MIN + n))
        cabac_window_refill(c);
    window   = c->window;
    c->bits -= n;
    do {
        const int64_t rest = window - half;
        const int64_t mask = rest >> 63;

        window = (uint64_t)(rest + (half & mask)) << 1;
        value  = value * 2 + 1 + (int)mask;
    } while (--n);
    c->window = window;
    return value;
}

/** The first byte the bins read so far haven't touched: where PCM samples start after the bin that announces them. */
av_unused static av_always_inline const uint8_t *cabac_next_byte(const CABACContext *c)
{
    return c->bytestream - ((c->bits - 9) >> 3);
}

/** How far the bins have read, for a decoder to notice that they went past bytestream_end: as far as bytestream itself is
 * with the usual engine, which is up to 2 bytes ahead. */
av_unused static av_always_inline const uint8_t *cabac_read_position(const CABACContext *c)
{
    return cabac_next_byte(c) + 1;
}

av_unused static int get_cabac_terminate(CABACContext *c)
{
    c->range -= 2;
    if (c->window < (uint64_t)(unsigned)c->range << 54) {
        if (c->range < 256) {
            c->range  += c->range;
            c->window += c->window;
            if (--c->bits < CABAC_WINDOW_MIN)
                cabac_window_refill(c);
        }
        return 0;
    }
    return c->bytestream - c->bytestream_start;
}
#define get_cabac_terminate get_cabac_terminate

av_unused static const uint8_t *skip_bytes(CABACContext *c, int n)
{
    const uint8_t *ptr = cabac_next_byte(c);

    if ((int)(c->bytestream_end - ptr) < n)
        return NULL;
    if (ff_init_cabac_decoder(c, ptr + n, c->bytestream_end - ptr - n) < 0)
        return NULL;
    return ptr;
}
#define skip_bytes skip_bytes
#else
/** The first byte the bins read so far haven't touched: where PCM samples start after the bin that announces them. */
av_unused static av_always_inline const uint8_t *cabac_next_byte(const CABACContext *c)
{
    const uint8_t *ptr = c->bytestream;

    if (c->low & 0x1)
        ptr--;
#if CABAC_BITS == 16
    if (c->low & 0x1FF)
        ptr--;
#endif
    return ptr;
}

/** How far the bins have read, for a decoder to notice that they went past bytestream_end. */
av_unused static av_always_inline const uint8_t *cabac_read_position(const CABACContext *c)
{
    return c->bytestream;
}
#endif /* CABAC_WINDOW */

/* On Xenon (VMX128) the refills and the bypass reads are inlined, so that a decoder that keeps its CABACContext in a
 * local (h264_cabac.c's residual decoding) keeps it in registers: once its address goes to a call, every bin stores
 * the context and the next loads it straight back, a load-hit-store that stalls the in-order core for tens of cycles. */
#if HAVE_VMX128
#define CABAC_HELPER_INLINE av_always_inline
#else
#define CABAC_HELPER_INLINE
#endif

#if !defined(get_cabac_bypass) || !defined(get_cabac_terminate)
static CABAC_HELPER_INLINE void refill(CABACContext *c){
#if CABAC_BITS == 16
        c->low+= (c->bytestream[0]<<9) + (c->bytestream[1]<<1);
#else
        c->low+= c->bytestream[0]<<1;
#endif
    c->low -= CABAC_MASK;
#if !UNCHECKED_BITSTREAM_READER
    if (c->bytestream < c->bytestream_end)
#endif
        c->bytestream += CABAC_BITS / 8;
}
#endif

#ifndef get_cabac_terminate
static inline void renorm_cabac_decoder_once(CABACContext *c){
    int shift= (uint32_t)(c->range - 0x100)>>31;
    c->range<<= shift;
    c->low  <<= shift;
    if(!(c->low & CABAC_MASK))
        refill(c);
}
#endif

#ifndef get_cabac_inline
static CABAC_HELPER_INLINE void refill2(CABACContext *c){
    int i;
    unsigned x;
#if !HAVE_FAST_CLZ
    x= c->low ^ (c->low-1);
    i= 7 - ff_h264_norm_shift[x>>(CABAC_BITS-1)];
#else
    i = ff_ctz(c->low) - CABAC_BITS;
#endif

    x= -CABAC_MASK;

#if CABAC_BITS == 16
        x+= (c->bytestream[0]<<9) + (c->bytestream[1]<<1);
#else
        x+= c->bytestream[0]<<1;
#endif

    c->low += x<<i;
#if !UNCHECKED_BITSTREAM_READER
    if (c->bytestream < c->bytestream_end)
#endif
        c->bytestream += CABAC_BITS/8;
}
#endif

#ifndef get_cabac_inline
static av_always_inline int get_cabac_inline(CABACContext *c, uint8_t * const state){
    int s = *state;
    int RangeLPS= ff_h264_lps_range[2*(c->range&0xC0) + s];
    int bit, lps_mask;

    c->range -= RangeLPS;
    lps_mask= ((c->range<<(CABAC_BITS+1)) - c->low)>>31;

    c->low -= (c->range<<(CABAC_BITS+1)) & lps_mask;
    c->range += (RangeLPS - c->range) & lps_mask;

    s^=lps_mask;
    *state= (ff_h264_mlps_state+128)[s];
    bit= s&1;

    lps_mask= ff_h264_norm_shift[c->range];
    c->range<<= lps_mask;
    c->low  <<= lps_mask;
    if(!(c->low & CABAC_MASK))
        refill2(c);
    return bit;
}
#endif

av_unused av_noinline static int get_cabac_noinline(CABACContext *c, uint8_t * const state){
    return get_cabac_inline(c,state);
}

av_unused static int get_cabac(CABACContext *c, uint8_t * const state){
    return get_cabac_inline(c,state);
}

#ifndef get_cabac_bypass
av_unused static CABAC_HELPER_INLINE int get_cabac_bypass(CABACContext *c){
    int range;
    c->low += c->low;

    if(!(c->low & CABAC_MASK))
        refill(c);

    range= c->range<<(CABAC_BITS+1);
    if(c->low < range){
        return 0;
    }else{
        c->low -= range;
        return 1;
    }
}
#endif

#ifndef get_cabac_bypass_sign
static av_always_inline int get_cabac_bypass_sign(CABACContext *c, int val){
    int range, mask;
    c->low += c->low;

    if(!(c->low & CABAC_MASK))
        refill(c);

    range= c->range<<(CABAC_BITS+1);
    c->low -= range;
    mask= c->low >> 31;
    range &= mask;
    c->low += range;
    return (val^mask)-mask;
}
#endif

/**
 * @return the number of bytes read or 0 if no end
 */
#ifndef get_cabac_terminate
av_unused static int get_cabac_terminate(CABACContext *c){
    c->range -= 2;
    if(c->low < c->range<<(CABAC_BITS+1)){
        renorm_cabac_decoder_once(c);
        return 0;
    }else{
        return c->bytestream - c->bytestream_start;
    }
}
#endif

/**
 * Skip @p n bytes and reset the decoder.
 * @return the address of the first skipped byte or NULL if there's less than @p n bytes left
 */
#ifndef skip_bytes
av_unused static const uint8_t* skip_bytes(CABACContext *c, int n) {
    const uint8_t *ptr = cabac_next_byte(c);

    if ((int) (c->bytestream_end - ptr) < n)
        return NULL;
    if (ff_init_cabac_decoder(c, ptr + n, c->bytestream_end - ptr - n) < 0)
        return NULL;

    return ptr;
}
#endif

#endif /* AVCODEC_CABAC_FUNCTIONS_H */
