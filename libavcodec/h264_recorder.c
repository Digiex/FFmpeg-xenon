/*
 * H.264 decoded as far as the bitstream goes: records for the graphics chip instead of samples.
 *
 * The filling of the records is that of libavcodec/records_ffmpeg.h of https://github.com/GOffrier-DEV/FFmpeg
 * (d53f852), used here under the licence below with its author's permission (2026-12-30).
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

#include <string.h>

#include "libavutil/macros.h"
#include "libavutil/mem_internal.h"

#include "avcodec.h"
#include "h264_parse.h"
#include "h264_ps.h"
#include "h264_recorder.h"
#include "h264data.h"
#include "h264dec.h"

H264Recorder *ff_h264_recorder(const AVCodecContext *avctx)
{
    H264Recorder *r = avctx->hwaccel ? NULL : avctx->hwaccel_context;
    return r && r->magic == H264_RECORDER_MAGIC ? r : NULL;
}

void ff_h264_recorder_levels(PPS *pps)
{
    // (level * 64 + 32) >> 6 is the level
    for (int i = 0; i < 6; i++)
        for (int q = 0; q <= QP_MAX_NUM; q++) {
            for (int x = 0; x < 16; x++)
                pps->dequant4_buffer[i][q][x] = 64;
            for (int x = 0; x < 64; x++)
                pps->dequant8_buffer[i][q][x] = 64;
        }
}

/* What FFmpeg's DC transforms multiply by, from the scaling list, as the tables hold 64. */
static int dc_factor(const PPS *pps, int list, int qp)
{
    return (ff_h264_dequant4_coeff_init[qp % 6][0] * pps->scaling_matrix4[list][0]) << (qp / 6 + 2);
}

static int number_of(const H264Context *h, const H264Recorder *r, const H264Picture *picture)
{
    return r->number ? r->number(r->opaque, picture->f) : picture - h->DPB;
}

void ff_h264_recorder_begin(H264Context *h)
{
    H264Recorder *const r = ff_h264_recorder(h->avctx);
    H264RecorderPicture *const p = &h->recorded;
    const PPS *const pps = h->ps.pps;
    const SPS *const sps = h->ps.sps;
    H264Head *head;
    int flat = 1;

    ff_h264_recorder_abandon(h);
    if (!r || r->samples)
        return;
    memset(p, 0, sizeof(*p));
    h->record_open = 1;
    if (h->picture_structure != PICT_FRAME || FRAME_MBAFF(h) || sps->bit_depth_luma != 8 || sps->bit_depth_chroma != 8 ||
        sps->chroma_format_idc != 1 || sps->transform_bypass) {
        p->error = AVERROR_PATCHWELCOME;
        return;
    }
    p->number = number_of(h, r, h->cur_pic_ptr);
    p->error = p->number < 0 ? AVERROR_EXTERNAL : r->begin(r->opaque, h->mb_width, h->mb_height, p);
    if (p->error < 0)
        return;
    h->recording = 1;
    head = p->head;
    memset(head, 0, sizeof(*head));
    head->target            = p->number;
    head->structure         = 3;
    head->constrained_intra = pps->constrained_intra_pred;
    for (int i = 0; i < 6; i++)
        memcpy(head->scale4[i], pps->scaling_matrix4[i], 16);
    memcpy(head->scale8[0], pps->scaling_matrix8[0], 64);
    memcpy(head->scale8[1], pps->scaling_matrix8[3], 64);
    for (int i = 0; i < 6 * 16; i++)
        flat &= head->scale4[i / 16][i % 16] == 16;
    for (int i = 0; i < 2 * 64; i++)
        flat &= head->scale8[i / 64][i % 64] == 16;
    head->scaling = !flat;
}

void ff_h264_recorder_slice(const H264Context *h, const H264SliceContext *sl)
{
    H264RecorderPicture *const p = &((H264Context *)h)->recorded;
    const H264Recorder *const r = ff_h264_recorder(h->avctx);
    const int number = sl->slice_num - 1;
    H264Slice *s;

    if (p->error < 0)
        return;
    if (number < 0 || number >= JX_MAX_SLICES || sl->data_partitioning) {
        p->error = AVERROR_PATCHWELCOME;
        return;
    }
    if (sl->mb_x + sl->mb_y * h->mb_width != p->next) {
        p->error = AVERROR_INVALIDDATA;     // one is missing before it; or they are out of order, which players rarely meet
        return;
    }
    while (p->slice_limit && number >= p->slice_limit)
        if ((p->error = r->grow(r->opaque, p, 0)) < 0)
            return;
    p->head->slices = number + 1;
    s = &p->slices[number];
    memset(s, 0, sizeof(*s));
    s->type   = sl->slice_type_nos == AV_PICTURE_TYPE_P ? 0 : sl->slice_type_nos == AV_PICTURE_TYPE_B ? 1 : 2;
    s->filter = sl->deblocking_filter == 2 ? 2 : !sl->deblocking_filter;    // FFmpeg swaps 0 and 1
    s->alpha  = sl->slice_alpha_c0_offset;
    s->beta   = sl->slice_beta_offset;
    s->chroma_qp_offset[0] = h->ps.pps->chroma_qp_index_offset[0];
    s->chroma_qp_offset[1] = h->ps.pps->chroma_qp_index_offset[1];
    s->weights = sl->pwt.use_weight;
    if (s->weights == 1) {
        s->luma_shift   = sl->pwt.luma_log2_weight_denom;
        s->chroma_shift = sl->pwt.chroma_log2_weight_denom;
    }
    memset(s->ref, JX_NO_REF, sizeof(s->ref));
    for (int l = 0; l < sl->list_count; l++) {
        s->refs[l] = sl->ref_count[l];
        for (int i = 0; i < sl->ref_count[l] && i < JX_MAX_REFS; i++) {
            int ref;
            if (!sl->ref_list[l][i].parent) {
                p->error = AVERROR_INVALIDDATA;
                return;
            }
            ref = number_of(h, r, sl->ref_list[l][i].parent);
            if (ref < 0) {
                p->error = AVERROR_EXTERNAL;
                return;
            }
            s->ref[l][i] = ref;
            if (s->weights != 1)
                continue;
            for (int k = 0; k < 2; k++) {
                s->luma[l][i][k] = sl->pwt.luma_weight[i][l][k];
                for (int c = 0; c < 2; c++)
                    s->chroma[l][i][c][k] = sl->pwt.use_weight_chroma ? sl->pwt.chroma_weight[i][l][c][k] : k ? 0 : 1 << s->chroma_shift;
            }
        }
    }
    if (s->weights == 2)
        for (int i = 0; i < s->refs[0]; i++)
            for (int k = 0; k < s->refs[1]; k++)
                s->implicit[i][k] = sl->pwt.implicit_weight[i][k][0];
}

static int direction(const H264SliceContext *sl, int type, int q, int l)
{
    if (l >= sl->list_count)
        return 0;
    return !!(IS_16X16(type) ? IS_DIR(type, 0, l) : IS_16X8(type) ? IS_DIR(type, q >> 1, l) :
              IS_8X16(type) ? IS_DIR(type, q & 1, l) : IS_DIR(sl->sub_mb_type[q], 0, l));
}

static void record_vectors(const H264Recorder *r, const H264SliceContext *sl, int type, H264Mb *m, H264RecorderPicture *p)
{
    int split = 0;

    for (int l = 0; l < 2; l++)
        for (int q = 0; q < 4; q++) {
            const int at = scan8[4 * q];
            m->u.ref[l][q] = -1;
            if (!direction(sl, type, q, l))
                continue;
            m->u.ref[l][q] = sl->ref_cache[l][at];
            memcpy(m->mv[l][q], sl->mv_cache[l][at], 4);
            for (int i = 1; i < 4; i++)
                split |= memcmp(sl->mv_cache[l][scan8[4 * q + i]], sl->mv_cache[l][at], 4) != 0;
        }
    if (split) {
        H264Fine *fine;
        if (p->fine_limit && p->head->fines >= p->fine_limit && (p->error = r->grow(r->opaque, p, 1)) < 0)
            return;
        fine = &p->fines[p->head->fines];
        m->flags |= JX_FINE;
        m->fine = p->head->fines++;
        memset(fine, 0, sizeof(*fine));
        for (int l = 0; l < 2; l++)
            for (int b = 0; b < 16; b++)
                if (m->u.ref[l][b >> 2] >= 0) {
                    const int at = scan8[b] - scan8[0];
                    memcpy(fine->mv[l][(at >> 3) * 4 + (at & 7)], sl->mv_cache[l][scan8[b]], 4);
                }
    }
}

/* All but the first of four coefficients in a word of 64 bits. */
#define NOT_FIRST (HAVE_BIGENDIAN ? UINT64_MAX >> 16 : UINT64_MAX << 16)

/* v is aligned; keep: of its first word, NOT_FIRST without the DC. Words of 64 bits, each loaded and stored once: the cells may lie in
 * write-combined memory, and a copy on the way would be stored and loaded straight back, for which Xenon waits. */
static av_always_inline void put_cell(H264RecorderPicture *p, const int16_t *v, uint64_t keep)
{
    volatile uint64_t *const to = (volatile uint64_t *)&p->cells[p->cell_count++];
    const av_alias64 *const from = (const av_alias64 *)v;

    to[0] = from[0].u64 & keep;
    to[1] = from[1].u64;
    to[2] = from[2].u64;
    to[3] = from[3].u64;
}

/* Whether any of n coefficients isn't 0, the first left out. */
static av_always_inline int others_of(const int16_t *v, int n)
{
    const av_alias64 *const from = (const av_alias64 *)v;
    uint64_t any = from[0].u64 & NOT_FIRST;

    for (int i = 1; i < n / 4; i++)
        any |= from[i].u64;
    return any != 0;
}

int ff_h264_recorder_mb(const H264Context *h, H264SliceContext *sl)
{
    static const uint8_t modes16[4] = { 2, 1, 0, 3 };
    H264RecorderPicture *const p = &((H264Context *)h)->recorded;
    const int type = h->cur_pic.mb_type[sl->mb_xy], at = sl->mb_x + sl->mb_y * h->mb_width;
    H264Mb *m;
    DECLARE_ALIGNED(16, int16_t, dc)[16 * 16 * 2];
    DECLARE_ALIGNED(16, int16_t, in)[64];
    DECLARE_ALIGNED(16, int16_t, cell)[16];

    if (p->error < 0) {
        if (!IS_SKIP(type))
            memset(sl->mb, 0, 768 * sizeof(*sl->mb));
        return 0;
    }
    if (at == p->next && p->cell_count + JX_CELLS_PER_MB > p->cell_limit) {
        H264Recorder *const r = ff_h264_recorder(h->avctx);
        if (r && r->more && r->more(r->opaque, p) < 0)
            p->error = AVERROR(ENOMEM);
    }
    if (!p->error && (at != p->next || p->cell_count + JX_CELLS_PER_MB > p->cell_limit))
        p->error = AVERROR_INVALIDDATA;
    if (p->error)
        return p->error;
    p->next++;
    m = &p->mbs[at];
    memset(m, 0, sizeof(*m));
    m->slice = sl->slice_num - 1;
    m->qp    = sl->qscale;
    m->cell  = p->cell_count;
    if (IS_INTRA_PCM(type)) {
        m->kind = JX_PCM;
        m->qp   = 0;    // the loop filter's
        for (int i = 0; i < 12; i++) {
            memcpy(cell, sl->intra_pcm_ptr + 32 * i, 32);
            put_cell(p, cell, UINT64_MAX);
        }
        return 0;
    }
    m->kind  = IS_INTRA16x16(type) ? JX_I16x16 : IS_INTRA(type) ? (IS_8x8DCT(type) ? JX_I8x8 : JX_I4x4) : JX_INTER;
    m->flags = (IS_8x8DCT(type) ? JX_T8x8 : 0) | (IS_SKIP(type) ? JX_SKIP : 0);
    if (m->kind) {
        // Modes above the standard's are DC with neighbours missing.
        m->modes = (sl->chroma_pred_mode > 3 ? 0 : sl->chroma_pred_mode) << 2;
        if (m->kind == JX_I16x16)
            m->modes |= sl->intra16x16_pred_mode > 3 ? 2 : modes16[sl->intra16x16_pred_mode];
        else
            for (int b = 0; b < 16; b++) {
                int mode = sl->intra4x4_pred_mode_cache[scan8[b]];
                if (mode < 0 || mode > 8)
                    mode = 2;
                if (m->kind == JX_I4x4)
                    m->u.pred[b >> 1] |= mode << 4 * (b & 1);
                else if (!(b & 3))
                    m->u.pred[b >> 2] = mode;
            }
    } else {
        record_vectors(ff_h264_recorder(h->avctx), sl, type, m, p);
        if (p->error < 0)
            return p->error;
    }
    if (IS_SKIP(type))
        return 0;    // cbp, mb and the counts are an older macroblock's
    if (m->kind == JX_I16x16 && sl->non_zero_count_cache[scan8[LUMA_DC_BLOCK_INDEX]]) {
        m->flags |= JX_LUMA_DC;
        memset(dc, 0, sizeof(dc));
        memcpy(in, sl->mb_luma_dc[0], 32);
        h->h264dsp.luma_dc_dequant_idct(dc, in, dc_factor(h->ps.pps, 0, sl->qscale));
        for (int b = 0; b < 16; b++)
            cell[b] = dc[16 * b];
        put_cell(p, cell, UINT64_MAX);
    }
    if (sl->cbp & 15)
        for (int b = 0; b < 16; b++) {
            const int whole = !!(m->flags & JX_T8x8), n = whole ? 64 : 16;
            const int16_t *const s = sl->mb + 16 * b;
            int others;
            uint64_t keep = UINT64_MAX;
            if ((whole && b & 3) || !(sl->cbp >> (b >> 2) & 1))
                continue;
            others = others_of(s, n);
            if (m->kind == JX_I16x16)
                keep = NOT_FIRST;
            if (!others && (m->kind == JX_I16x16 || !s[0]))
                continue;
            for (int i = 0; i < n; i += 16)
                put_cell(p, s + i, i ? UINT64_MAX : keep);
            m->coded |= (whole ? 15 : 1) << b;
            if (!whole && !others)
                m->dconly |= 1 << b;
        }
    if (sl->cbp & 0x30) {
        int any = 0;
        memset(cell, 0, 32);
        for (int l = 0; l < 2; l++)
            if (sl->non_zero_count_cache[scan8[CHROMA_DC_BLOCK_INDEX + l]]) {
                memcpy(dc, sl->mb + 256 * (1 + l), 128);
                h->h264dsp.chroma_dc_dequant_idct(dc, dc_factor(h->ps.pps, (m->kind ? 1 : 4) + l, sl->chroma_qp[l]));
                for (int b = 0; b < 4; b++)
                    any |= cell[4 * l + b] = dc[16 * b];
            }
        if (any) {
            m->flags |= JX_CHROMA_DC;
            put_cell(p, cell, UINT64_MAX);
        }
    }
    if (sl->cbp & 0x20)
        for (int b = 0; b < 8; b++) {
            const int16_t *const s = sl->mb + 256 * (1 + (b >> 2)) + 16 * (b & 3);
            if (!others_of(s, 16))
                continue;
            put_cell(p, s, NOT_FIRST);
            m->coded_c |= 1 << b;
        }
    memset(sl->mb, 0, 768 * sizeof(*sl->mb));    // the transforms would have
    return 0;
}

void ff_h264_recorder_end(H264Context *h)
{
    H264Recorder *const r = ff_h264_recorder(h->avctx);
    H264RecorderPicture *const p = &h->recorded;

    if (!r || !h->cur_pic_ptr)
        return;
    if (r->samples) {
        r->end(r->opaque, number_of(h, r, h->cur_pic_ptr), h->cur_pic_ptr->poc, h->cur_pic_ptr->f, p);
        return;
    }
    if (!h->record_open)
        return;
    if (!p->error && p->next != h->mb_width * h->mb_height)
        p->error = AVERROR_INVALIDDATA;
    r->end(r->opaque, p->number, h->cur_pic_ptr->poc, h->cur_pic_ptr->f, p);
    h->record_open = h->recording = 0;
}

void ff_h264_recorder_abandon(H264Context *h)
{
    H264Recorder *const r = ff_h264_recorder(h->avctx);

    if (h->record_open && r) {
        if (!h->recorded.error)
            h->recorded.error = AVERROR_INVALIDDATA;
        r->end(r->opaque, h->recorded.number, 0, NULL, &h->recorded);
    }
    h->record_open = h->recording = 0;
}
