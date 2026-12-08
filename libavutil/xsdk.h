/*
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
 * The Xbox 360 (xsdk): where FFmpeg's own threads run.
 */

#ifndef AVUTIL_XSDK_H
#define AVUTIL_XSDK_H

/**
 * Sets the hardware threads (bit n for Xenon's hardware thread n, 0-5) that
 * the threads FFmpeg starts from now on are placed on, round-robin. 0, the
 * default, places them round-robin over all six, from the hardware thread
 * after their creator's. Does nothing on other platforms.
 */
void av_xsdk_set_hardware_threads(unsigned mask);

#endif /* AVUTIL_XSDK_H */
