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
#include "libavutil/mem_internal.h"
#include "libavutil/ppc/cpu.h"
#include "libavutil/ppc/util_altivec.h"

#include "libavcodec/h264qpel.h"

#include "hpeldsp_altivec.h"

/* On VMX128 (Xenon), without integer vector multiplies, the template multiplies with shifts and adds. */
#if HAVE_ALTIVEC

#define PUT_OP_U8_ALTIVEC(d, s, dst) d = s
#define AVG_OP_U8_ALTIVEC(d, s, dst) d = vec_avg(dst, s)

#define OP_U8_ALTIVEC                          PUT_OP_U8_ALTIVEC
#define PREFIX_h264_qpel16_h_lowpass_altivec   put_h264_qpel16_h_lowpass_altivec
#define PREFIX_h264_qpel16_h_lowpass_num       altivec_put_h264_qpel16_h_lowpass_num
#define PREFIX_h264_qpel16_v_lowpass_altivec   put_h264_qpel16_v_lowpass_altivec
#define PREFIX_h264_qpel16_v_lowpass_num       altivec_put_h264_qpel16_v_lowpass_num
#define PREFIX_h264_qpel16_hv_lowpass_altivec  put_h264_qpel16_hv_lowpass_altivec
#define PREFIX_h264_qpel16_hv_lowpass_num      altivec_put_h264_qpel16_hv_lowpass_num
#include "h264qpel_template.c"
#undef OP_U8_ALTIVEC
#undef PREFIX_h264_qpel16_h_lowpass_altivec
#undef PREFIX_h264_qpel16_h_lowpass_num
#undef PREFIX_h264_qpel16_v_lowpass_altivec
#undef PREFIX_h264_qpel16_v_lowpass_num
#undef PREFIX_h264_qpel16_hv_lowpass_altivec
#undef PREFIX_h264_qpel16_hv_lowpass_num

#define OP_U8_ALTIVEC                          AVG_OP_U8_ALTIVEC
#define PREFIX_h264_qpel16_h_lowpass_altivec   avg_h264_qpel16_h_lowpass_altivec
#define PREFIX_h264_qpel16_h_lowpass_num       altivec_avg_h264_qpel16_h_lowpass_num
#define PREFIX_h264_qpel16_v_lowpass_altivec   avg_h264_qpel16_v_lowpass_altivec
#define PREFIX_h264_qpel16_v_lowpass_num       altivec_avg_h264_qpel16_v_lowpass_num
#define PREFIX_h264_qpel16_hv_lowpass_altivec  avg_h264_qpel16_hv_lowpass_altivec
#define PREFIX_h264_qpel16_hv_lowpass_num      altivec_avg_h264_qpel16_hv_lowpass_num
#include "h264qpel_template.c"
#undef OP_U8_ALTIVEC
#undef PREFIX_h264_qpel16_h_lowpass_altivec
#undef PREFIX_h264_qpel16_h_lowpass_num
#undef PREFIX_h264_qpel16_v_lowpass_altivec
#undef PREFIX_h264_qpel16_v_lowpass_num
#undef PREFIX_h264_qpel16_hv_lowpass_altivec
#undef PREFIX_h264_qpel16_hv_lowpass_num

#define H264_MC(OPNAME, SIZE, CODETYPE) \
static void OPNAME ## h264_qpel ## SIZE ## _mc00_ ## CODETYPE (uint8_t *dst, const uint8_t *src, ptrdiff_t stride)\
{\
    ff_ ## OPNAME ## pixels ## SIZE ## _ ## CODETYPE(dst, src, stride, SIZE);\
}\
\
static void OPNAME ## h264_qpel ## SIZE ## _mc10_ ## CODETYPE(uint8_t *dst, const uint8_t *src, ptrdiff_t stride)\
{ \
    DECLARE_ALIGNED(16, uint8_t, half)[SIZE*SIZE];\
    put_h264_qpel ## SIZE ## _h_lowpass_ ## CODETYPE(half, src, SIZE, stride);\
    OPNAME ## pixels ## SIZE ## _l2_ ## CODETYPE(dst, src, half, stride, stride, SIZE);\
}\
\
static void OPNAME ## h264_qpel ## SIZE ## _mc20_ ## CODETYPE(uint8_t *dst, const uint8_t *src, ptrdiff_t stride)\
{\
    OPNAME ## h264_qpel ## SIZE ## _h_lowpass_ ## CODETYPE(dst, src, stride, stride);\
}\
\
static void OPNAME ## h264_qpel ## SIZE ## _mc30_ ## CODETYPE(uint8_t *dst, const uint8_t *src, ptrdiff_t stride)\
{\
    DECLARE_ALIGNED(16, uint8_t, half)[SIZE*SIZE];\
    put_h264_qpel ## SIZE ## _h_lowpass_ ## CODETYPE(half, src, SIZE, stride);\
    OPNAME ## pixels ## SIZE ## _l2_ ## CODETYPE(dst, src+1, half, stride, stride, SIZE);\
}\
\
static void OPNAME ## h264_qpel ## SIZE ## _mc01_ ## CODETYPE(uint8_t *dst, const uint8_t *src, ptrdiff_t stride)\
{\
    DECLARE_ALIGNED(16, uint8_t, half)[SIZE*SIZE];\
    put_h264_qpel ## SIZE ## _v_lowpass_ ## CODETYPE(half, src, SIZE, stride);\
    OPNAME ## pixels ## SIZE ## _l2_ ## CODETYPE(dst, src, half, stride, stride, SIZE);\
}\
\
static void OPNAME ## h264_qpel ## SIZE ## _mc02_ ## CODETYPE(uint8_t *dst, const uint8_t *src, ptrdiff_t stride)\
{\
    OPNAME ## h264_qpel ## SIZE ## _v_lowpass_ ## CODETYPE(dst, src, stride, stride);\
}\
\
static void OPNAME ## h264_qpel ## SIZE ## _mc03_ ## CODETYPE(uint8_t *dst, const uint8_t *src, ptrdiff_t stride)\
{\
    DECLARE_ALIGNED(16, uint8_t, half)[SIZE*SIZE];\
    put_h264_qpel ## SIZE ## _v_lowpass_ ## CODETYPE(half, src, SIZE, stride);\
    OPNAME ## pixels ## SIZE ## _l2_ ## CODETYPE(dst, src+stride, half, stride, stride, SIZE);\
}\
\
static void OPNAME ## h264_qpel ## SIZE ## _mc11_ ## CODETYPE(uint8_t *dst, const uint8_t *src, ptrdiff_t stride)\
{\
    DECLARE_ALIGNED(16, uint8_t, halfH)[SIZE*SIZE];\
    DECLARE_ALIGNED(16, uint8_t, halfV)[SIZE*SIZE];\
    put_h264_qpel ## SIZE ## _h_lowpass_ ## CODETYPE(halfH, src, SIZE, stride);\
    put_h264_qpel ## SIZE ## _v_lowpass_ ## CODETYPE(halfV, src, SIZE, stride);\
    OPNAME ## pixels ## SIZE ## _l2_ ## CODETYPE(dst, halfH, halfV, stride, SIZE, SIZE);\
}\
\
static void OPNAME ## h264_qpel ## SIZE ## _mc31_ ## CODETYPE(uint8_t *dst, const uint8_t *src, ptrdiff_t stride)\
{\
    DECLARE_ALIGNED(16, uint8_t, halfH)[SIZE*SIZE];\
    DECLARE_ALIGNED(16, uint8_t, halfV)[SIZE*SIZE];\
    put_h264_qpel ## SIZE ## _h_lowpass_ ## CODETYPE(halfH, src, SIZE, stride);\
    put_h264_qpel ## SIZE ## _v_lowpass_ ## CODETYPE(halfV, src+1, SIZE, stride);\
    OPNAME ## pixels ## SIZE ## _l2_ ## CODETYPE(dst, halfH, halfV, stride, SIZE, SIZE);\
}\
\
static void OPNAME ## h264_qpel ## SIZE ## _mc13_ ## CODETYPE(uint8_t *dst, const uint8_t *src, ptrdiff_t stride)\
{\
    DECLARE_ALIGNED(16, uint8_t, halfH)[SIZE*SIZE];\
    DECLARE_ALIGNED(16, uint8_t, halfV)[SIZE*SIZE];\
    put_h264_qpel ## SIZE ## _h_lowpass_ ## CODETYPE(halfH, src + stride, SIZE, stride);\
    put_h264_qpel ## SIZE ## _v_lowpass_ ## CODETYPE(halfV, src, SIZE, stride);\
    OPNAME ## pixels ## SIZE ## _l2_ ## CODETYPE(dst, halfH, halfV, stride, SIZE, SIZE);\
}\
\
static void OPNAME ## h264_qpel ## SIZE ## _mc33_ ## CODETYPE(uint8_t *dst, const uint8_t *src, ptrdiff_t stride)\
{\
    DECLARE_ALIGNED(16, uint8_t, halfH)[SIZE*SIZE];\
    DECLARE_ALIGNED(16, uint8_t, halfV)[SIZE*SIZE];\
    put_h264_qpel ## SIZE ## _h_lowpass_ ## CODETYPE(halfH, src + stride, SIZE, stride);\
    put_h264_qpel ## SIZE ## _v_lowpass_ ## CODETYPE(halfV, src+1, SIZE, stride);\
    OPNAME ## pixels ## SIZE ## _l2_ ## CODETYPE(dst, halfH, halfV, stride, SIZE, SIZE);\
}\
\
static void OPNAME ## h264_qpel ## SIZE ## _mc22_ ## CODETYPE(uint8_t *dst, const uint8_t *src, ptrdiff_t stride)\
{\
    DECLARE_ALIGNED(16, int16_t, tmp)[SIZE*(SIZE+8)];\
    OPNAME ## h264_qpel ## SIZE ## _hv_lowpass_ ## CODETYPE(dst, tmp, src, stride, SIZE, stride);\
}\
\
static void OPNAME ## h264_qpel ## SIZE ## _mc21_ ## CODETYPE(uint8_t *dst, const uint8_t *src, ptrdiff_t stride)\
{\
    DECLARE_ALIGNED(16, uint8_t, halfH)[SIZE*SIZE];\
    DECLARE_ALIGNED(16, uint8_t, halfHV)[SIZE*SIZE];\
    DECLARE_ALIGNED(16, int16_t, tmp)[SIZE*(SIZE+8)];\
    put_h264_qpel ## SIZE ## _h_lowpass_ ## CODETYPE(halfH, src, SIZE, stride);\
    put_h264_qpel ## SIZE ## _hv_lowpass_ ## CODETYPE(halfHV, tmp, src, SIZE, SIZE, stride);\
    OPNAME ## pixels ## SIZE ## _l2_ ## CODETYPE(dst, halfH, halfHV, stride, SIZE, SIZE);\
}\
\
static void OPNAME ## h264_qpel ## SIZE ## _mc23_ ## CODETYPE(uint8_t *dst, const uint8_t *src, ptrdiff_t stride)\
{\
    DECLARE_ALIGNED(16, uint8_t, halfH)[SIZE*SIZE];\
    DECLARE_ALIGNED(16, uint8_t, halfHV)[SIZE*SIZE];\
    DECLARE_ALIGNED(16, int16_t, tmp)[SIZE*(SIZE+8)];\
    put_h264_qpel ## SIZE ## _h_lowpass_ ## CODETYPE(halfH, src + stride, SIZE, stride);\
    put_h264_qpel ## SIZE ## _hv_lowpass_ ## CODETYPE(halfHV, tmp, src, SIZE, SIZE, stride);\
    OPNAME ## pixels ## SIZE ## _l2_ ## CODETYPE(dst, halfH, halfHV, stride, SIZE, SIZE);\
}\
\
static void OPNAME ## h264_qpel ## SIZE ## _mc12_ ## CODETYPE(uint8_t *dst, const uint8_t *src, ptrdiff_t stride)\
{\
    DECLARE_ALIGNED(16, uint8_t, halfV)[SIZE*SIZE];\
    DECLARE_ALIGNED(16, uint8_t, halfHV)[SIZE*SIZE];\
    DECLARE_ALIGNED(16, int16_t, tmp)[SIZE*(SIZE+8)];\
    put_h264_qpel ## SIZE ## _v_lowpass_ ## CODETYPE(halfV, src, SIZE, stride);\
    put_h264_qpel ## SIZE ## _hv_lowpass_ ## CODETYPE(halfHV, tmp, src, SIZE, SIZE, stride);\
    OPNAME ## pixels ## SIZE ## _l2_ ## CODETYPE(dst, halfV, halfHV, stride, SIZE, SIZE);\
}\
\
static void OPNAME ## h264_qpel ## SIZE ## _mc32_ ## CODETYPE(uint8_t *dst, const uint8_t *src, ptrdiff_t stride)\
{\
    DECLARE_ALIGNED(16, uint8_t, halfV)[SIZE*SIZE];\
    DECLARE_ALIGNED(16, uint8_t, halfHV)[SIZE*SIZE];\
    DECLARE_ALIGNED(16, int16_t, tmp)[SIZE*(SIZE+8)];\
    put_h264_qpel ## SIZE ## _v_lowpass_ ## CODETYPE(halfV, src+1, SIZE, stride);\
    put_h264_qpel ## SIZE ## _hv_lowpass_ ## CODETYPE(halfHV, tmp, src, SIZE, SIZE, stride);\
    OPNAME ## pixels ## SIZE ## _l2_ ## CODETYPE(dst, halfV, halfHV, stride, SIZE, SIZE);\
}\

#if HAVE_BIGENDIAN
#define put_unligned_store(s, dest) {    \
    tmp1 = vec_ld(0, dest);              \
    mask = vec_lvsl(0, dest);            \
    tmp2 = vec_ld(15, dest);             \
    edges = vec_perm(tmp2, tmp1, mask);  \
    align = vec_lvsr(0, dest);           \
    tmp2 = vec_perm(s, edges, align);    \
    tmp1 = vec_perm(edges, s, align);    \
    vec_st(tmp2, 15, dest);              \
    vec_st(tmp1, 0 , dest);              \
 }
#else
#define put_unligned_store(s, dest) vec_vsx_st(s, 0, dest);
#endif /* HAVE_BIGENDIAN */

static inline void put_pixels16_l2_altivec( uint8_t * dst, const uint8_t * src1,
                                    const uint8_t * src2, int dst_stride,
                                    int src_stride1, int h)
{
    int i;
    vec_u8 a, b, d, mask_;
#if HAVE_BIGENDIAN
    vec_u8 tmp1, tmp2, mask, edges, align;
    mask_ = vec_lvsl(0, src2);
#endif

    for (i = 0; i < h; i++) {
        a = unaligned_load(i * src_stride1, src1);
        b = load_with_perm_vec(i * 16, src2, mask_);
        d = vec_avg(a, b);
        put_unligned_store(d, dst);
        dst += dst_stride;
    }
}

#if HAVE_BIGENDIAN
#define avg_unligned_store(s, dest){            \
    tmp1 = vec_ld(0, dest);                     \
    mask = vec_lvsl(0, dest);                   \
    tmp2 = vec_ld(15, dest);                    \
    a = vec_avg(vec_perm(tmp1, tmp2, mask), s); \
    edges = vec_perm(tmp2, tmp1, mask);         \
    align = vec_lvsr(0, dest);                  \
    tmp2 = vec_perm(a, edges, align);           \
    tmp1 = vec_perm(edges, a, align);           \
    vec_st(tmp2, 15, dest);                     \
    vec_st(tmp1, 0 , dest);                     \
 }
#else
#define avg_unligned_store(s, dest){            \
    a = vec_avg(vec_vsx_ld(0, dst), s);         \
    vec_vsx_st(a, 0, dst);                      \
 }
#endif /* HAVE_BIGENDIAN */

static inline void avg_pixels16_l2_altivec( uint8_t * dst, const uint8_t * src1,
                                    const uint8_t * src2, int dst_stride,
                                    int src_stride1, int h)
{
    int i;
    vec_u8 a, b, d, mask_;

#if HAVE_BIGENDIAN
    vec_u8 tmp1, tmp2, mask, edges, align;
    mask_ = vec_lvsl(0, src2);
#endif

    for (i = 0; i < h; i++) {
        a = unaligned_load(i * src_stride1, src1);
        b = load_with_perm_vec(i * 16, src2, mask_);
        d = vec_avg(a, b);
        avg_unligned_store(d, dst);
        dst += dst_stride;
    }
}

/* Implemented but could be faster
#define put_pixels16_l2_altivec(d,s1,s2,ds,s1s,h) put_pixels16_l2(d,s1,s2,ds,s1s,16,h)
#define avg_pixels16_l2_altivec(d,s1,s2,ds,s1s,h) avg_pixels16_l2(d,s1,s2,ds,s1s,16,h)
 */

H264_MC(put_, 16, altivec)
H264_MC(avg_, 16, altivec)
#endif /* HAVE_ALTIVEC */

#if HAVE_VMX128
/* 8x8 on VMX128 (Xenon), as FFmpeg's AltiVec code has only 16x16: the 6-tap filters 8 pixels a row, in halfwords
 * (words for the second pass of hv), with shifts and adds for the multiplies VMX128 lacks. Bit for bit the C
 * template's: the same sums, rounding and clamping (vec_packsu clamps as the crop table does). */

/* 16 bytes from p, at any alignment (the aligned loads never leave the page p's bytes are in). */
static av_always_inline vec_u8 q8_load(const uint8_t *p)
{
    return vec_perm(vec_ld(0, p), vec_ld(15, p), vec_lvsl(0, p));
}

/* The first 8 bytes of v as halfwords. */
static av_always_inline vec_s16 q8_wide(vec_u8 v)
{
    return (vec_s16)vec_mergeh(vec_splat_u8(0), v);
}

/* Stores v's first 8 bytes at p, 4-byte aligned: rotated to p's place in its 16 bytes, a word at a time. */
static av_always_inline void q8_store(uint8_t *p, vec_u8 v)
{
    const vec_u32 w = (vec_u32)vec_perm(v, v, vec_lvsr(0, p));
    vec_ste(w, 0, (uint32_t *)p);
    vec_ste(w, 4, (uint32_t *)p);
}

/* 20 * a - 5 * b + c, halfwords. */
static av_always_inline vec_s16 q8_taps16(vec_s16 a, vec_s16 b, vec_s16 c)
{
    const vec_s16 a20 = vec_add(vec_sl(a, vec_splat_u16(4)), vec_sl(a, vec_splat_u16(2)));
    const vec_s16 b5 = vec_add(vec_sl(b, vec_splat_u16(2)), b);
    return vec_add(vec_sub(a20, b5), c);
}

/* The same in words. */
static av_always_inline vec_s32 q8_taps32(vec_s32 a, vec_s32 b, vec_s32 c)
{
    const vec_s32 a20 = vec_add(vec_sl(a, vec_splat_u32(4)), vec_sl(a, vec_splat_u32(2)));
    const vec_s32 b5 = vec_add(vec_sl(b, vec_splat_u32(2)), b);
    return vec_add(vec_sub(a20, b5), c);
}

/* A row's horizontal filter, before rounding: from src[-2] to src[10]. */
static av_always_inline vec_s16 q8_h(const uint8_t *src)
{
    const vec_u8 v = q8_load(src - 2);
    const vec_s16 m2 = q8_wide(v), m1 = q8_wide(vec_sld(v, v, 1)), p0 = q8_wide(vec_sld(v, v, 2));
    const vec_s16 p1 = q8_wide(vec_sld(v, v, 3)), p2 = q8_wide(vec_sld(v, v, 4)), p3 = q8_wide(vec_sld(v, v, 5));
    return q8_taps16(vec_add(p0, p1), vec_add(m1, p2), vec_add(m2, p3));
}

/* (x + 16) >> 5, clamped to 0-255, in the first 8 bytes. */
static av_always_inline vec_u8 q8_round5(vec_s16 x)
{
    const vec_s16 r = vec_sra(vec_add(x, vec_sl(vec_splat_s16(1), vec_splat_u16(4))), vec_splat_u16(5));
    return vec_packsu(r, r);
}

#define Q8_PUT(dst, v) q8_store(dst, v)
#define Q8_AVG(dst, v) q8_store(dst, vec_avg(q8_load(dst), v))

#define Q8_LOWPASS(OPNAME, OP)                                                                                        \
static void OPNAME ## h264_qpel8_h_lowpass_vmx128(uint8_t *dst, const uint8_t *src, int dstStride, int srcStride)    \
{                                                                                                                     \
    for (int i = 0; i < 8; i++) {                                                                                     \
        OP(dst, q8_round5(q8_h(src)));                                                                                \
        dst += dstStride;                                                                                             \
        src += srcStride;                                                                                             \
    }                                                                                                                 \
}                                                                                                                     \
                                                                                                                      \
static void OPNAME ## h264_qpel8_v_lowpass_vmx128(uint8_t *dst, const uint8_t *src, int dstStride, int srcStride)    \
{                                                                                                                     \
    vec_s16 r[13];                                                                                                    \
    src -= 2 * srcStride;                                                                                             \
    for (int j = 0; j < 13; j++)                                                                                      \
        r[j] = q8_wide(q8_load(src + j * srcStride));                                                                 \
    for (int i = 0; i < 8; i++) {                                                                                     \
        OP(dst, q8_round5(q8_taps16(vec_add(r[i + 2], r[i + 3]), vec_add(r[i + 1], r[i + 4]),                         \
                                    vec_add(r[i], r[i + 5]))));                                                       \
        dst += dstStride;                                                                                             \
    }                                                                                                                 \
}                                                                                                                     \
                                                                                                                      \
static void OPNAME ## h264_qpel8_hv_lowpass_vmx128(uint8_t *dst, int16_t *unused, const uint8_t *src,               \
                                                   int dstStride, int tmpStride, int srcStride)                       \
{                                                                                                                     \
    vec_s32 hi[13], lo[13];                                                                                           \
    const vec_s32 v512 = vec_sl(vec_splat_s32(1), vec_splat_u32(9));                                                 \
    const vec_u32 v10 = vec_splat_u32(10);                                                                            \
    (void)unused;                                                                                                     \
    (void)tmpStride;                                                                                                  \
    src -= 2 * srcStride;                                                                                             \
    for (int j = 0; j < 13; j++) {                                                                                    \
        const vec_s16 t = q8_h(src + j * srcStride);                                                                  \
        hi[j] = vec_unpackh(t);                                                                                       \
        lo[j] = vec_unpackl(t);                                                                                       \
    }                                                                                                                 \
    for (int i = 0; i < 8; i++) {                                                                                     \
        const vec_s32 h = vec_sra(vec_add(q8_taps32(vec_add(hi[i + 2], hi[i + 3]), vec_add(hi[i + 1], hi[i + 4]),     \
                                                    vec_add(hi[i], hi[i + 5])), v512), v10);                          \
        const vec_s32 l = vec_sra(vec_add(q8_taps32(vec_add(lo[i + 2], lo[i + 3]), vec_add(lo[i + 1], lo[i + 4]),     \
                                                    vec_add(lo[i], lo[i + 5])), v512), v10);                          \
        const vec_s16 x = vec_packs(h, l);                                                                            \
        OP(dst, vec_packsu(x, x));                                                                                    \
        dst += dstStride;                                                                                             \
    }                                                                                                                 \
}                                                                                                                     \
                                                                                                                      \
static void ff_ ## OPNAME ## pixels8_vmx128(uint8_t *dst, const uint8_t *src, ptrdiff_t stride, int h)              \
{                                                                                                                     \
    for (int i = 0; i < h; i++) {                                                                                     \
        OP(dst, q8_load(src));                                                                                        \
        dst += stride;                                                                                                \
        src += stride;                                                                                                \
    }                                                                                                                 \
}                                                                                                                     \
                                                                                                                      \
/* The rounded average of src1 (its own stride) and src2 (rows of 8), put or averaged into dst. */                    \
static void OPNAME ## pixels8_l2_vmx128(uint8_t *dst, const uint8_t *src1, const uint8_t *src2,                     \
                                         int dstStride, int src1Stride, int h)                                        \
{                                                                                                                     \
    for (int i = 0; i < h; i++) {                                                                                     \
        OP(dst, vec_avg(q8_load(src1), q8_load(src2)));                                                               \
        dst += dstStride;                                                                                             \
        src1 += src1Stride;                                                                                           \
        src2 += 8;                                                                                                    \
    }                                                                                                                 \
}

Q8_LOWPASS(put_, Q8_PUT)
Q8_LOWPASS(avg_, Q8_AVG)

H264_MC(put_, 8, vmx128)
H264_MC(avg_, 8, vmx128)
#endif /* HAVE_VMX128 */

av_cold void ff_h264qpel_init_ppc(H264QpelContext *c, int bit_depth)
{
#if HAVE_ALTIVEC
    const int high_bit_depth = bit_depth > 8;

    if (!PPC_ALTIVEC(av_get_cpu_flags()))
        return;

    if (!high_bit_depth) {
#define dspfunc(PFX, IDX, NUM) \
        c->PFX ## _pixels_tab[IDX][ 0] = PFX ## NUM ## _mc00_altivec; \
        c->PFX ## _pixels_tab[IDX][ 1] = PFX ## NUM ## _mc10_altivec; \
        c->PFX ## _pixels_tab[IDX][ 2] = PFX ## NUM ## _mc20_altivec; \
        c->PFX ## _pixels_tab[IDX][ 3] = PFX ## NUM ## _mc30_altivec; \
        c->PFX ## _pixels_tab[IDX][ 4] = PFX ## NUM ## _mc01_altivec; \
        c->PFX ## _pixels_tab[IDX][ 5] = PFX ## NUM ## _mc11_altivec; \
        c->PFX ## _pixels_tab[IDX][ 6] = PFX ## NUM ## _mc21_altivec; \
        c->PFX ## _pixels_tab[IDX][ 7] = PFX ## NUM ## _mc31_altivec; \
        c->PFX ## _pixels_tab[IDX][ 8] = PFX ## NUM ## _mc02_altivec; \
        c->PFX ## _pixels_tab[IDX][ 9] = PFX ## NUM ## _mc12_altivec; \
        c->PFX ## _pixels_tab[IDX][10] = PFX ## NUM ## _mc22_altivec; \
        c->PFX ## _pixels_tab[IDX][11] = PFX ## NUM ## _mc32_altivec; \
        c->PFX ## _pixels_tab[IDX][12] = PFX ## NUM ## _mc03_altivec; \
        c->PFX ## _pixels_tab[IDX][13] = PFX ## NUM ## _mc13_altivec; \
        c->PFX ## _pixels_tab[IDX][14] = PFX ## NUM ## _mc23_altivec; \
        c->PFX ## _pixels_tab[IDX][15] = PFX ## NUM ## _mc33_altivec

        dspfunc(put_h264_qpel, 0, 16);
        dspfunc(avg_h264_qpel, 0, 16);
#undef dspfunc
#if HAVE_VMX128
#define dspfunc(PFX, IDX, NUM) \
        c->PFX ## _pixels_tab[IDX][ 0] = PFX ## NUM ## _mc00_vmx128; \
        c->PFX ## _pixels_tab[IDX][ 1] = PFX ## NUM ## _mc10_vmx128; \
        c->PFX ## _pixels_tab[IDX][ 2] = PFX ## NUM ## _mc20_vmx128; \
        c->PFX ## _pixels_tab[IDX][ 3] = PFX ## NUM ## _mc30_vmx128; \
        c->PFX ## _pixels_tab[IDX][ 4] = PFX ## NUM ## _mc01_vmx128; \
        c->PFX ## _pixels_tab[IDX][ 5] = PFX ## NUM ## _mc11_vmx128; \
        c->PFX ## _pixels_tab[IDX][ 6] = PFX ## NUM ## _mc21_vmx128; \
        c->PFX ## _pixels_tab[IDX][ 7] = PFX ## NUM ## _mc31_vmx128; \
        c->PFX ## _pixels_tab[IDX][ 8] = PFX ## NUM ## _mc02_vmx128; \
        c->PFX ## _pixels_tab[IDX][ 9] = PFX ## NUM ## _mc12_vmx128; \
        c->PFX ## _pixels_tab[IDX][10] = PFX ## NUM ## _mc22_vmx128; \
        c->PFX ## _pixels_tab[IDX][11] = PFX ## NUM ## _mc32_vmx128; \
        c->PFX ## _pixels_tab[IDX][12] = PFX ## NUM ## _mc03_vmx128; \
        c->PFX ## _pixels_tab[IDX][13] = PFX ## NUM ## _mc13_vmx128; \
        c->PFX ## _pixels_tab[IDX][14] = PFX ## NUM ## _mc23_vmx128; \
        c->PFX ## _pixels_tab[IDX][15] = PFX ## NUM ## _mc33_vmx128

        dspfunc(put_h264_qpel, 1, 8);
        dspfunc(avg_h264_qpel, 1, 8);
#undef dspfunc
#endif /* HAVE_VMX128 */
    }
#endif /* HAVE_ALTIVEC */
}
