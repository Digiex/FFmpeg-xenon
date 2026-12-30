/*
 * The VMX128 inverse DCTs, and the motion of WMV 8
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

#ifndef AVCODEC_PPC_IDCTDSP_VMX128_H
#define AVCODEC_PPC_IDCTDSP_VMX128_H

#include <stddef.h>
#include <stdint.h>

struct IDCTDSPContext;

/* Replace the C functions c has with those of the same results. */
void ff_idctdsp_init_vmx128(struct IDCTDSPContext *c);
void ff_wmv2dsp_init_vmx128(struct IDCTDSPContext *c);

/* WMV 8's motion: tab is the decoder's put_mspel_pixels_tab. */
void ff_wmv2_mspel_init_vmx128(void (*tab[8])(uint8_t *dst, const uint8_t *src, ptrdiff_t stride));

#endif /* AVCODEC_PPC_IDCTDSP_VMX128_H */
