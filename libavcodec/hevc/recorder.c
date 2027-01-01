/*
 * HEVC decoded as far as the bitstream goes: writes libavcodec/hevc_recorder.h's records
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

#include "libavutil/error.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/macros.h"
#include "libavutil/mem.h"

#include "hevcdec.h"
#include "recorder.h"

int ff_hevc_recorder_init(HEVCContext *s)
{
    AVCodecContext *const avctx = s->avctx;
    HEVCRecorder *const r = avctx->hwaccel ? NULL : avctx->hwaccel_context;

    if (!r || r->magic != HEVC_RECORDER_MAGIC)
        return 0;
    s->recording = av_mallocz(sizeof(*s->recording));
    if (!s->recording)
        return AVERROR(ENOMEM);
    s->recording->recorder = r;
    return 0;
}

void ff_hevc_recorder_free(HEVCContext *s)
{
    if (s->recording) {
        ff_hevc_recorder_end(s, NULL);
        av_freep(&s->recording->levels[0]);
        av_freep(&s->recording->levels[1]);
    }
    av_freep(&s->recording);
}

void ff_hevc_recorder_packet(HEVCContext *s)
{
    if (s->recording)
        s->avctx->hwaccel_context = s->recording->recorder;     // frame threads pass that field around
}

/* The kinds of picture the records don't take. */
static int refused(const HEVCContext *s, const HEVCLayerContext *l)
{
    const HEVCPPS *const pps = s->pps;
    const HEVCSPS *const sps = pps->sps;

    return l != &s->layers[0] || s->avctx->active_thread_type == FF_THREAD_SLICE || sps->chroma_format_idc != 1 ||
           sps->bit_depth != sps->bit_depth_chroma || sps->bit_depth > 12 || sps->width > 4096 || sps->height > 4096 ||
           sps->pcm_enabled || pps->transquant_bypass_enable_flag || sps->range_extension || pps->pps_range_extensions_flag;
}

void ff_hevc_recorder_begin(HEVCContext *s, const HEVCLayerContext *l)
{
    HEVCRecording *const g = s->recording;
    HEVCRecorderPicture *p;
    HevcHead *head;
    const HEVCPPS *const pps = s->pps;
    const HEVCSPS *const sps = pps->sps;

    if (!g)
        return;
    ff_hevc_recorder_end(s, NULL);
    p = &g->picture;
    memset(p, 0, sizeof(*p));
    g->open = 1;
    g->blocks = g->leveled = 0;
    p->number = g->recorder->number(g->recorder->opaque, s->cur_frame->f);
    if (refused(s, l)) {
        p->error = AVERROR_PATCHWELCOME;
        return;
    }
    if (g->width != (sps->width + 3) >> 2 || g->height != (sps->height + 3) >> 2) {
        g->width  = (sps->width  + 3) >> 2;
        g->height = (sps->height + 3) >> 2;
        for (int i = 0; i < 2; i++) {
            av_freep(&g->levels[i]);
            g->levels[i] = av_malloc_array(g->width * g->height, sizeof(*g->levels[i]));
        }
    }
    if (!g->levels[0] || !g->levels[1]) {
        g->width = g->height = 0;
        p->error = AVERROR(ENOMEM);
        return;
    }
    p->buffering = sps->temporal_layer[sps->max_sub_layers - 1].max_dec_pic_buffering;
    head = &p->head;
    head->width    = sps->width;
    head->height   = sps->height;
    head->target   = p->number;
    head->bits     = sps->bit_depth;
    head->log2_ctb = sps->log2_ctb_size;
    head->flags    = (sps->strong_intra_smoothing_enabled ? HEVC_HEAD_STRONG      : 0) |
                     (pps->transform_skip_enabled_flag    ? HEVC_HEAD_SKIPS       : 0) |
                     (pps->constrained_intra_pred_flag    ? HEVC_HEAD_CONSTRAINED : 0) |
                     (pps->weighted_pred_flag             ? HEVC_HEAD_WEIGHTS_P   : 0) |
                     (pps->weighted_bipred_flag           ? HEVC_HEAD_WEIGHTS_B   : 0);
    p->error = p->number < 0 ? AVERROR_EXTERNAL : g->recorder->begin(g->recorder->opaque, p);
    g->active = p->error >= 0;
    if (g->active)
        p->error = 0;
}

void ff_hevc_recorder_slice(HEVCContext *s)
{
    HEVCRecording *const g = s->recording;
    HEVCRecorderPicture *const p = g ? &g->picture : NULL;
    const SliceHeader *const sh = &s->sh;
    HevcSlice *out;
    int weighted;

    if (!ff_hevc_recording(s) || p->error)
        return;
    if (s->pps->ctb_addr_rs_to_ts[sh->slice_ctb_addr_rs] != g->blocks) {
        p->error = AVERROR_INVALIDDATA;     // one is missing before it
        return;
    }
    if (sh->dependent_slice_segment_flag)
        return;
    if (p->head.slices == HEVC_RECORD_SLICES) {
        p->error = AVERROR_PATCHWELCOME;
        return;
    }
    out = &p->slices[p->head.slices++];
    memset(out, 0, sizeof(*out));
    out->type = sh->slice_type;
    if (sh->slice_type == HEVC_SLICE_I)
        return;
    weighted = sh->slice_type == HEVC_SLICE_B ? s->pps->weighted_bipred_flag : s->pps->weighted_pred_flag;
    if (weighted) {
        out->luma_shift   = sh->luma_log2_weight_denom;
        out->chroma_shift = sh->chroma_log2_weight_denom;
    }
    for (int list = 0; list < (sh->slice_type == HEVC_SLICE_B ? 2 : 1); list++)
        for (int i = 0; i < FFMIN(sh->nb_refs[list], HEVC_RECORD_REFS); i++) {
            const HEVCFrame *const ref = s->cur_frame->refPicList[list].ref[i];
            const int number = ref && ref->f ? g->recorder->number(g->recorder->opaque, ref->f) : -1;

            g->refs[list][i] = number < 0 ? HEVC_NO_PICTURE : number;
            if (!weighted)
                continue;
            out->luma[list][i][0] = list ? sh->luma_weight_l1[i] : sh->luma_weight_l0[i];
            out->luma[list][i][1] = list ? sh->luma_offset_l1[i] : sh->luma_offset_l0[i];
            for (int c = 0; c < 2; c++) {
                out->chroma[list][i][c][0] = list ? sh->chroma_weight_l1[i][c] : sh->chroma_weight_l0[i][c];
                out->chroma[list][i][c][1] = list ? sh->chroma_offset_l1[i][c] : sh->chroma_offset_l0[i][c];
            }
        }
}

/* Room for `needed` records in a pool: its index, or -1. */
static int64_t room(HEVCRecording *g, int pool, int needed)
{
    HEVCRecorderPicture *const p = &g->picture;
    HEVCRecorderPool *const q = &p->pools[pool];

    if (p->error)
        return -1;
    if (q->limit - q->count < needed) {
        const int error = g->recorder->more ? g->recorder->more(g->recorder->opaque, p, pool, needed) : AVERROR(ENOSPC);
        if (error < 0) {
            p->error = error;
            return -1;
        }
    }
    q->count += needed;
    return q->count - needed;
}

void ff_hevc_recorder_block(const HEVCContext *s, const HEVCLayerContext *l, const HEVCSPS *sps, int rx, int ry)
{
    HEVCRecording *const g = s->recording;
    const HEVCPPS *const pps = s->pps;
    const int slices = !s->sh.slice_loop_filter_across_slices_enabled_flag;
    const int tiles  = pps->tiles_enabled_flag && !pps->loop_filter_across_tiles_enabled_flag;
    const SAOParams *const sao = &l->sao[ry * sps->ctb_width + rx];
    HevcSao *out;

    if (!ff_hevc_recording(s) || g->picture.error)
        return;
    g->blocks++;
    out = g->picture.saos[ry * sps->ctb_width + rx];
    memset(out, 0, 3 * sizeof(*out));
    if (!sps->sao_enabled || s->avctx->skip_loop_filter >= AVDISCARD_ALL)
        return;
    for (int c = 0; c < 3; c++, out++) {
        const int type = sao->type_idx[c];

        if (type != SAO_BAND && type != SAO_EDGE)
            continue;
        out->type  = type == SAO_BAND ? 1 : 2;
        out->place = type == SAO_BAND ? sao->band_position[c] : sao->eo_class[c];
        for (int i = 0; i < 4; i++)
            out->offset[i] = sao->offset_val[c][i + 1];
        g->picture.head.flags |= HEVC_HEAD_SAO;
    }

    // Between two blocks the later one's flags count.
    for (int i = 0; i < 9 && (slices || tiles); i++) {
        const int x = rx + i % 3 - 1, y = ry + i / 3 - 1, from = ry * sps->ctb_width + rx, to = y * sps->ctb_width + x;
        const int bit = i - (i > 4);

        if (i == 4 || x < 0 || y < 0 || x >= sps->ctb_width || y >= sps->ctb_height || l->tab_slice_address[to] == -1 ||
            pps->ctb_addr_rs_to_ts[to] > pps->ctb_addr_rs_to_ts[from])
            continue;
        if ((slices && l->tab_slice_address[to] != l->tab_slice_address[from]) ||
            (tiles && pps->tile_id[pps->ctb_addr_rs_to_ts[to]] != pps->tile_id[pps->ctb_addr_rs_to_ts[from]])) {
            for (int c = 0; c < 3; c++) {
                g->picture.saos[from][c].walls |= 1 << bit;
                g->picture.saos[to][c].walls   |= 1 << (7 - bit);
            }
            g->picture.head.flags |= HEVC_HEAD_WALLS;
        }
    }
}

void ff_hevc_recorder_unit(const HEVCContext *s, const MvField *mv, int x, int y, int width, int height)
{
    HEVCRecording *const g = s->recording;
    HEVCRecorderPicture *const p = &g->picture;
    const int64_t n = room(g, HEVC_POOL_UNITS, 1);
    HevcUnit *u;

    if (n < 0)
        return;
    u = (HevcUnit *)p->pools[HEVC_POOL_UNITS].data + n;
    u->where = x >> 2 | y >> 2 << 10 | ((width >> 2) - 1) << 20 | ((height >> 2) - 1) << 24;
    u->index = 0;
    u->slice = p->head.slices - 1;
    for (int list = 0; list < 2; list++) {
        if (mv->pred_flag & (PF_L0 << list)) {
            u->ref[list]   = g->refs[list][mv->ref_idx[list]];
            u->index      |= mv->ref_idx[list] << 4 * list;
            u->mv[list][0] = mv->mv[list].x;
            u->mv[list][1] = mv->mv[list].y;
            if (u->ref[list] == HEVC_NO_PICTURE)
                p->error = AVERROR_INVALIDDATA;
        } else {
            u->ref[list] = HEVC_NO_PICTURE;
            u->mv[list][0] = u->mv[list][1] = 0;
        }
    }
}

/* Of the bits of a mask, those for 4 luma samples each that lie inside [0, end) from its start on. */
static unsigned up_to(int end)
{
    return end <= 0 ? 0 : end >= 64 ? 0xFFFF : (1u << (end >> 2)) - 1;
}

void ff_hevc_recorder_intra(const HEVCLocalContext *lc, const HEVCPPS *pps, int x0, int y0, int log2_size, int chroma)
{
    const HEVCContext *const s = lc->parent;
    const HEVCSPS *const sps = pps->sps;
    HEVCRecording *const g = s->recording;
    HEVCRecorderPicture *const p = &g->picture;
    const int size  = 1 << (log2_size + chroma);    // in luma samples
    const int count = size >> 2;                    // units a side
    const unsigned near = (1u << count) - 1, all = (1u << 2 * count) - 1;
    const int mode = chroma ? lc->tu.intra_pred_mode_c : lc->tu.intra_pred_mode;
    const int size_tb = size >> sps->log2_min_tb_size;
    const int x_tb = (x0 >> sps->log2_min_tb_size) & sps->tb_mask;
    const int y_tb = (y0 >> sps->log2_min_tb_size) & sps->tb_mask;
    const int x4 = x0 >> 2, y4 = y0 >> 2;
    unsigned left = 0, up = 0, need_left, need_up;
    int corner = lc->na.cand_up_left, need_corner = 1, level = 0;
    uint16_t *levels;
    HevcIntra *out;
    int64_t n;

#define ADDRESS(x, y) pps->min_tb_addr_zs[(y) * (sps->tb_mask + 2) + (x)]
    if (lc->na.cand_left)
        left |= near;
    if (lc->na.cand_bottom_left && ADDRESS(x_tb, y_tb) > ADDRESS(x_tb - 1, (y_tb + size_tb) & sps->tb_mask))
        left |= all & ~near;
    if (lc->na.cand_up)
        up |= near;
    if (lc->na.cand_up_right && ADDRESS(x_tb, y_tb) > ADDRESS((x_tb + size_tb) & sps->tb_mask, y_tb - 1))
        up |= all & ~near;
#undef ADDRESS
    left &= up_to(sps->height - y0);
    up   &= up_to(sps->width  - x0);
    if (pps->constrained_intra_pred_flag) {
        const MvField *const mvf = s->cur_frame->tab_mvf;
#define INTRA(x, y) (mvf[((y) >> sps->log2_min_pu_size) * sps->min_pu_width + ((x) >> sps->log2_min_pu_size)].pred_flag == PF_INTRA)
        for (int i = 0; i < 2 * count; i++) {
            if (left >> i & 1 && !INTRA(x0 - 1, y0 + 4 * i))
                left &= ~(1u << i);
            if (up >> i & 1 && !INTRA(x0 + 4 * i, y0 - 1))
                up &= ~(1u << i);
        }
        corner = corner && INTRA(x0 - 1, y0 - 1);
#undef INTRA
    }

    /* What the mode reads: the sample next to a side's end counts, for the filter of the neighbours and for planar's. */
    need_left = need_up = near;
    if (mode == INTRA_PLANAR)
        need_left = need_up = near | 1u << count;
    else if (mode >= 2 && mode < 10) {
        need_left = all;
        need_up   = 0;
    } else if (mode > 26) {
        need_left = 0;
        need_up   = all;
    } else if (mode == INTRA_DC)
        need_corner = 0;
    else if (mode != 10 && mode != 26)
        need_left = need_up = near | 1u << count;
    if (sps->strong_intra_smoothing_enabled && !chroma && log2_size == 5)
        need_left = need_up = all;              // the ends decide on the filter
    if ((need_left & ~left) || (need_up & ~up) || (need_corner && !corner)) {
        need_left = need_up = all;              // others' samples stand in
        need_corner = 1;
    }
    need_left &= left;
    need_up   &= up;

    if (!g->leveled) {
        memset(g->levels[0], 0, g->width * g->height * sizeof(uint16_t));
        memset(g->levels[1], 0, g->width * g->height * sizeof(uint16_t));
        g->leveled = 1;
    }
    levels = g->levels[chroma] + y4 * g->width + x4;
    if (need_corner && corner)
        level = levels[-g->width - 1];
    for (int i = 0; i < 2 * count; i++) {
        if (need_left >> i & 1)
            level = FFMAX(level, levels[i * g->width - 1]);
        if (need_up >> i & 1)
            level = FFMAX(level, levels[i - g->width]);
    }
    level++;
    for (int y = 0; y < FFMIN(count, g->height - y4); y++)
        for (int x = 0; x < FFMIN(count, g->width - x4); x++)
            levels[y * g->width + x] = level;

    n = room(g, HEVC_POOL_INTRAS, 1);
    if (n < 0)
        return;
    p->head.levels = FFMAX(p->head.levels, level);
    out = (HevcIntra *)p->pools[HEVC_POOL_INTRAS].data + n;
    out->where = HEVC_WHERE(x0 >> chroma, y0 >> chroma, log2_size) | chroma << 22 | mode << 24 | (unsigned)!!corner << 30;
    out->left  = left;
    out->up    = up;
    out->level = level;
    out->residual = 0;
    g->intra[chroma] = out;
}

void ff_hevc_recorder_transform(const HEVCLocalContext *lc, const int16_t *coeffs, int x0, int y0, int log2_size, int plane,
                                int kind, int last)
{
    HEVCRecording *const g = lc->parent->recording;
    HEVCRecorderPicture *const p = &g->picture;
    const int size = 1 << log2_size, groups = last + 1, intra = lc->cu.pred_mode == MODE_INTRA;
    HevcTransform t = { HEVC_WHERE(x0 >> !!plane, y0 >> !!plane, log2_size) | plane << 22 | kind << 24 | (intra ? HEVC_OF_INTRA : 0) };
    int64_t n;

    if (last < 0 && !coeffs[0])
        return;
    if (last < 0 && kind != HEVC_DCT) {     // a block of 4x4, with a cell as any
        n = room(g, HEVC_POOL_CELLS, 1);
        if (n < 0)
            return;
        t.cell = n;
        t.rows = 1;
        ((HevcCell *)p->pools[HEVC_POOL_CELLS].data)[n] = (HevcCell){ { coeffs[0] } };
    } else if (last < 0) {
        t.where |= HEVC_DC_ONLY;
        t.cell   = coeffs[0];
    } else {
        uint8_t rows[8] = { 0 };    // of each column, up to its last with a coefficient
        int columns = 0, count = 0;
        HevcCell *out;

        for (int x = 0; x < groups; x++) {
            for (int y = groups - 1; y >= 0 && !rows[x]; y--) {
                const int16_t *const in = coeffs + (y * size + x) * 4;

                if (AV_RN64(in) | AV_RN64(in + size) | AV_RN64(in + 2 * size) | AV_RN64(in + 3 * size))
                    rows[x] = y + 1;
            }
            if (rows[x])
                columns = x + 1;
        }
        if (!columns)
            return;
        if (size == 8 && (columns > 1 || rows[0] > 1))
            columns = rows[0] = rows[1] = 2;
        columns = columns > 4 ? 8 : columns > 2 ? 4 : columns;
        for (int x = 0; x < columns; x++) {
            rows[x] = rows[x] > 4 ? 8 : rows[x] > 2 ? 4 : FFMAX(rows[x], 1);
            count  += rows[x];
            t.rows |= (uint32_t)rows[x] << 4 * x;
        }
        n = room(g, HEVC_POOL_CELLS, count);
        if (n < 0)
            return;
        t.cell = n;
        out = (HevcCell *)p->pools[HEVC_POOL_CELLS].data + n;
        for (int x = 0; x < columns; x++)
            for (int y = 0; y < rows[x]; y++, out++)
                for (int i = 0; i < 4; i++)
                    AV_COPY64(out->v + 4 * i, coeffs + (y * size + x) * 4 + i * size);  // the unaligned one goes byte by byte on Xenon
    }
    n = room(g, HEVC_POOL_TRANSFORMS, 1);
    if (n < 0)
        return;
    ((HevcTransform *)p->pools[HEVC_POOL_TRANSFORMS].data)[n] = t;
    if (intra)
        g->intra[!!plane]->residual |= plane == 2 ? 2 : 1;
}

void ff_hevc_recorder_end(HEVCContext *s, const HEVCLayerContext *l)
{
    HEVCRecording *const g = s->recording;
    HEVCRecorderPicture *p;

    if (!g || !g->open)
        return;
    p = &g->picture;
    if (!p->error && (!l || g->blocks != l->sps->ctb_size))
        p->error = AVERROR_INVALIDDATA;
    if (!p->error && s->avctx->skip_loop_filter < AVDISCARD_ALL)
        ff_hevc_recorder_edges(s, l, p->edges, p->head.edges);
    g->open = g->active = 0;
    g->recorder->end(g->recorder->opaque, l ? s->poc : 0, l ? l->cur_frame->f : NULL, p);
}
