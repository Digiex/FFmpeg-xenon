/*
 * HEVC decoded as far as the bitstream goes: the decoder's side of libavcodec/hevc_recorder.h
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

#ifndef AVCODEC_HEVC_RECORDER_INTERNAL_H
#define AVCODEC_HEVC_RECORDER_INTERNAL_H

#include "libavcodec/hevc_recorder.h"
#include "hevcdec.h"

typedef struct HEVCRecording {
    HEVCRecorder *recorder;
    HEVCRecorderPicture picture;
    int open;                ///< the recorder's end has to be called
    int active;              ///< the picture being decoded is recorded
    int blocks;              ///< coding tree blocks parsed
    uint8_t refs[2][HEVC_RECORD_REFS]; ///< numbers of the slice's references
    uint16_t *levels[2];     ///< of what has been predicted, luma and chroma, for each 4x4 luma samples: 0 for inter
    int width, height;       ///< of those, in 4 luma samples
    int leveled;             ///< they're this picture's
    HevcIntra *intra[2];     ///< the last one, luma and chroma
} HEVCRecording;

/** Whether the picture is recorded. */
static av_always_inline int ff_hevc_recording(const HEVCContext *s)
{
    return s->recording && s->recording->active;
}

/** Whether no samples are made: the frames may have no memory for any, those of pictures that aren't recorded neither. */
static av_always_inline int ff_hevc_records_only(const HEVCContext *s)
{
    return s->recording && !s->recording->recorder->samples;
}

int ff_hevc_recorder_init(HEVCContext *s);
void ff_hevc_recorder_free(HEVCContext *s);
/** Before a packet. */
void ff_hevc_recorder_packet(HEVCContext *s);
/** Once a picture's references are known, while the next thread still waits. */
void ff_hevc_recorder_begin(HEVCContext *s, const HEVCLayerContext *l);
void ff_hevc_recorder_slice(HEVCContext *s);
/** After a coding tree block's offsets are parsed. */
void ff_hevc_recorder_block(const HEVCContext *s, const HEVCLayerContext *l, const HEVCSPS *sps, int rx, int ry);
void ff_hevc_recorder_unit(const HEVCContext *s, const MvField *mv, int x, int y, int width, int height);
void ff_hevc_recorder_intra(const HEVCLocalContext *lc, const HEVCPPS *pps, int x0, int y0, int log2_size, int chroma);
/** kind: HEVC_DCT and so on. last: the highest row or column of 4x4 groups that can have a coefficient, or -1 if coeffs[0]
 *  is the only one there is, and the only one set. */
void ff_hevc_recorder_transform(const HEVCLocalContext *lc, const int16_t *coeffs, int x0, int y0, int log2_size, int plane,
                                int kind, int last);
/** The picture's edges to filter, in filter.c. */
void ff_hevc_recorder_edges(const HEVCContext *s, const HEVCLayerContext *l, HevcEdge *edges, uint32_t *counts);
/** Ends the picture; l is NULL after an error. */
void ff_hevc_recorder_end(HEVCContext *s, const HEVCLayerContext *l);

#endif /* AVCODEC_HEVC_RECORDER_INTERNAL_H */
