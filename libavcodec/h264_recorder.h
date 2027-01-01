/*
 * H.264 decoded as far as the bitstream goes: what a picture's samples are made from, written as records
 * (xsdk/gpu/h264_records.h) for the graphics chip, instead of the samples.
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

#ifndef AVCODEC_H264_RECORDER_H
#define AVCODEC_H264_RECORDER_H

#include "libavutil/frame.h"
#include "xsdk/gpu/h264_records.h"

#define H264_RECORDER_MAGIC 0x48525832

typedef struct H264RecorderPicture {
    H264Head *head;
    H264Slice *slices;
    H264Mb *mbs;             ///< one a macroblock
    H264Cell *cells;
    H264Fine *fines;
    uint32_t slice_limit;    ///< room for so many slices. 0: for JX_MAX_SLICES
    uint32_t fine_limit;     ///< and fines. 0: for one a macroblock
    uint32_t cell_limit;
    uint32_t cell_count;     ///< the next one's index: written, unless more moves it
    int number;              ///< the picture's, set before begin
    int next;                ///< macroblocks written, in order without gaps
    int error;               ///< an AVERROR: the records are not whole or the picture is of a kind they don't take
    void *user;              ///< for begin to set
} H264RecorderPicture;

/**
 * Set as the decoder's AVCodecContext.hwaccel_context before avcodec_open2(), with no hwaccel and with one thread or
 * frame threads. It and what it points to have to last as long as the decoder.
 *
 * With frame threads begin is called in decoding order, one call at a time; it may wait for memory that an earlier
 * picture's end frees. end is called once for each picture, from any thread and in any order: with an error and no user
 * for one that begin refused or never saw.
 */
typedef struct H264Recorder {
    uint32_t magic;
    int samples;             ///< decode as ever, only call end
    /** A picture starts: gives where to write. A negative return leaves it out. */
    int (*begin)(void *opaque, int mb_width, int mb_height, H264RecorderPicture *picture);
    /** There is no room for JX_CELLS_PER_MB cells more: sets cell_count and cell_limit to where there is, in the same
     *  cells. It may wait for memory as begin does. A negative return ends the records. NULL: cells holds a whole picture's. */
    int (*more)(void *opaque, H264RecorderPicture *picture);
    /** There is no room for another slice, or another fine: makes slices or fines larger, with what they hold, and raises its
     *  limit. A negative return ends the records. Needed where a limit is set. */
    int (*grow)(void *opaque, H264RecorderPicture *picture, int fines);
    /** The number, below 255, that the records give a picture or a reference, or a negative one. NULL: that of the
     *  decoder's own picture, below 36, which a later picture can take while this one is still shown. */
    int (*number)(void *opaque, const AVFrame *frame);
    /** It ends. number: as in the records. frame: with samples set the finished picture. */
    void (*end)(void *opaque, int number, int poc, const AVFrame *frame, const H264RecorderPicture *picture);
    void *opaque;
} H264Recorder;

struct AVCodecContext;
struct H264Context;
struct H264SliceContext;
struct PPS;

/** The context's recorder, or NULL. */
H264Recorder *ff_h264_recorder(const struct AVCodecContext *avctx);
/** Leaves the levels as they are in the stream: the graphics chip scales them. */
void ff_h264_recorder_levels(struct PPS *pps);
/** After a picture's first slice header, while the next thread still waits. */
void ff_h264_recorder_begin(struct H264Context *h);
void ff_h264_recorder_slice(const struct H264Context *h, const struct H264SliceContext *sl);
/** After a macroblock's parsing. Clears its coefficients. */
int ff_h264_recorder_mb(const struct H264Context *h, struct H264SliceContext *sl);
void ff_h264_recorder_end(struct H264Context *h);
/** After a packet: ends a picture that an error left open. */
void ff_h264_recorder_abandon(struct H264Context *h);

#endif /* AVCODEC_H264_RECORDER_H */
