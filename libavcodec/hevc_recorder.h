/*
 * HEVC decoded as far as the bitstream goes: what a picture's samples are made from, written as records
 * (xsdk/gpu/hevc_records.h) for the graphics chip, instead of the samples.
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

#ifndef AVCODEC_HEVC_RECORDER_H
#define AVCODEC_HEVC_RECORDER_H

#include "libavutil/frame.h"
#include "xsdk/gpu/hevc_records.h"

#define HEVC_RECORDER_MAGIC 0x48525832

enum { HEVC_POOL_UNITS, HEVC_POOL_TRANSFORMS, HEVC_POOL_CELLS, HEVC_POOL_INTRAS, HEVC_POOLS };

/** Records whose number the picture decides. */
typedef struct HEVCRecorderPool {
    void *data;              ///< HevcUnit, HevcTransform, HevcCell or HevcIntra
    uint32_t count;          ///< the next one's index: written, unless more moves it
    uint32_t limit;
} HEVCRecorderPool;

typedef struct HEVCRecorderPicture {
    HevcHead head;           ///< all but slices, levels, edges, HEVC_HEAD_SAO and HEVC_HEAD_WALLS is there at begin
    HevcSlice *slices;       ///< HEVC_RECORD_SLICES
    HevcSao (*saos)[3];      ///< one a coding tree block, in rows
    HevcEdge *edges;         ///< room for hevc_recorder_edges()
    HEVCRecorderPool pools[HEVC_POOLS];
    int number;              ///< the picture's, set before begin
    int buffering;           ///< the most pictures the stream has a decoder keep, this one among them, set before begin
    int error;               ///< an AVERROR: the records are not whole or the picture is of a kind they don't take
    void *user;              ///< for begin to set
} HEVCRecorderPicture;

/** The edges a picture can have. */
static inline int hevc_recorder_edges(int width, int height)
{
    return (width / 8) * (height / 4) + (width / 4) * (height / 8) + (width / 16) * (height / 8) + (width / 8) * (height / 16);
}

/**
 * Set as the decoder's AVCodecContext.hwaccel_context before avcodec_open2(), with no hwaccel and with one thread or
 * frame threads. It and what it points to have to last as long as the decoder.
 *
 * With frame threads begin is called in decoding order, one call at a time; it may wait for memory that an earlier
 * picture's end frees. end is called once for each picture, from any thread and in any order: with an error and no user
 * for one that begin refused or never saw. The pictures' film grain, if they have any, is left out.
 */
typedef struct HEVCRecorder {
    uint32_t magic;
    int samples;             ///< make the samples too, as ever
    /** A picture starts: gives where to write. A negative return leaves it out. */
    int (*begin)(void *opaque, HEVCRecorderPicture *picture);
    /** There is no room in a pool for the records that come next, `needed` in a row (at most 64): sets its count and
     *  limit to where there is, in the same data. It may wait for memory as begin does. A negative return ends the
     *  records. NULL: the pools hold a whole picture's. */
    int (*more)(void *opaque, HEVCRecorderPicture *picture, int pool, int needed);
    /** The number, below 255, that the records give a picture or a reference, or a negative one. */
    int (*number)(void *opaque, const AVFrame *frame);
    /** It ends. frame: the picture, or NULL if an error left it open; finished with samples set. */
    void (*end)(void *opaque, int poc, const AVFrame *frame, const HEVCRecorderPicture *picture);
    void *opaque;
} HEVCRecorder;

#endif /* AVCODEC_HEVC_RECORDER_H */
