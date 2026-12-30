/*
 * Turns a picture's records into the lists the shaders read; they have the layouts at their heads.
 *
 * jx_rows (macroblock rows y0 to y1, any thread, best right after they were parsed), then jx_merge (one thread, after
 * all pieces), then jx_finish (a piece, any thread). jx_build does all three.
 *
 * From xenon/gpu/lists.h of https://github.com/GOffrier-DEV/FFmpeg (d53f852), used here under FFmpeg's licence, the
 * LGPL 2.1 or later, with its author's permission (2026-12-30). Changed: GCC, and no frames with macroblock pairs.
 */
#ifndef JX_LISTS_H
#define JX_LISTS_H
#include "h264_records.h"
#include <string.h>
#ifndef JX_TICK
#define JX_TICK(n)
#endif
#if defined(__powerpc__) /* where x and y lie in a vector read as one dword; fetching ahead */
#define JX_XS 16
#define JX_YS 0
#define JX_AHEAD(p, o) __asm__ volatile("dcbt %0,%1" ::"b%"(o), "r"(p))
#else
#define JX_XS 0
#define JX_YS 16
#define JX_AHEAD(p, o)
#endif
typedef h264_u32 jx32;
typedef h264_u16 jx16;
typedef h264_u8 jx8;
enum {
    JX_PAD = 4,
    JX_MAX_LEVELS = 1024,
    JX_NONE = 65535,
    JX_WEIGHTS = 8192,
    JX_KEYS = 256,
    JX_CLASSES = 16,
    JX_PARTS = 8,
    JX_REFS = 32 /* slots */,
    JX_PAIRED = 24 /* slots with fields */,
    JX_ID_KINDS = 5 /* what a sampler can be set to with S slots: S slots or 2 S fields, 2 * slot + bottom; MBAFF: S
                       slots, then for macroblocks of the top field 2 S fields, of the bottom field 2 S. 2 lists * 5 * S
                       * JX_KEYS must fit into 16 bits: S <= 25 */
};
typedef struct JxDraw {
    jx32 shader, first, count, pic;
} JxDraw; /* pic: library picture number the reference sampler needs */
typedef struct JxLevel {
    jx32 luma[4][2], chroma[2][2];
} JxLevel; /* first, count of i4, i8, i16, pcm (vertices) and ic, pcm */
typedef struct JxWeight {
    jx32 stamp;
    jx16 id, on;
} JxWeight;
/* one intra macroblock. a: 31..16 address, 15..12 luma quarters with residual, 11..8 chroma, 7..4 modes, 2..0 kind.
   need: 15..0 blocks 0..3, each left 1, up 2, up right 4, up left 8; 18..16 chroma left, up, up left; 23..20 neighbour
   macroblock may be used: left 1, up 2, up right 4, up left 8; 27..24 the same, and it is an inter macroblock. p0, p1:
   pred[0..7], first one on top; PCM: p0 = cell */
typedef struct JxIntra {
    jx32 a, need, p0, p1;
} JxIntra;
typedef struct JxPart { /* one piece: rows y0..y1 - 1 */
    int y0, y1, error, inter, lists;
    jx32 seen[4];            /* seen: bit per reference picture */
    jx32 first[8], count[8]; /* vertices: t4, t4one, t4val, t4d, t8, t8dc, c4dc, c4 */
    jx32 *line, *tmp, *tmpEnd, *tmpFine;
    jx32 nFine;
    JxIntra *intra;
    jx32 *code, nIntra, lastRow, intraBefore; /* code: 5 per intra macroblock; lastRow: first entry of row y1 - 1 */
    jx32 *counts;                             /* counts[4 * ids * JX_KEYS] */
    JxWeight weight[3][33 * 33];              /* frame macroblocks, MBAFF: of the top field, of the bottom field */
    jx32 stamp, nWeight, maxWeight;
} JxPart;
typedef struct JxLists {
    /* memory the GPU reads, given by the caller */
    jx32 *t4a, *t4b, *t8, *c4, *edge, *unit, *cunit, *placeY, *placeC, *fineItem;
    jx16 *item, *weightOf, *order;
    float *weight;
    /* memory of the CPU: jx_attach */
    JxPart part[JX_PARTS];
    int parts;
    jx8 *cls;
    jx16 *edgeNo, *base;
    jx32 *levelCount, *line, zero;
    int w, ids /* 32, with fields JX_ID_KINDS * slots */, field /* 1: a field picture, 2: MBAFF */,
        depth /* bits per sample - 8 */, edgeUnits,
        edgeCunits; /* edgeNo: number of the edge record, per inter macroblock; base: first number per level * 8 + kind;
                       line: two rows of blocks above */
    jx32 nEdge, nUnit, nCunit, nPlaceY, nItem, nFine;
    int intra, inter, lists, levels, lumaDraws[2],
        chromaDraws[2]; /* draws of the first and the second (averaging) pass */
    JxLevel level[JX_MAX_LEVELS];
    JxDraw luma[2][8192], chroma[2][512];
    /* MBAFF: jx_pairs() */ const H264FieldWeights *fieldWeights;
    jx32 *mUnit, *mBlock, *mWave;
    int mWaves;
    jx32 mPack[3][2], mOut[3][2], mLevel[JX_MAX_LEVELS][6][2],
        mRange[512][8]
              [2]; /* first, count: blocks to pack (frame, top, bottom), to bring out (frame, field; the frame ones once
                      more per macroblock, for chroma), vertices per level and kind, entries per wave and kind */
    jx32 kind[JX_CLASSES]
             [2]; /* first, count in order[] per class of macroblock: 8 nothing on edges 1 and 3, 4 left edge of the
                     next one strong, 2 top edge strong, 1 the one above has nothing on edges 1 and 3 */
} JxLists;
typedef struct JxBuilder {
    int w, h, n;
    jx32 zero; /* number of a cell that holds zeros */
} JxBuilder;
/* Sorting key of one 8x8 block and list, 8 bits: 7 = vector y bit 3 (chroma phase), 6 weighted, 5..2 fractions x | y <<
   2, 1 = vector y bit 2 (with bit 7: luma phase), 0 luma residual. So the chroma draws are runs of the same order.
   Above it: 8..12 picture, 13 second list of two, 14 vectors below 8x8 */

#define JX_TAKE(f, t, c)                                                                                               \
    f = (t *)p;                                                                                                        \
    p += (((size_t)(c)) * sizeof(t) + 127) & ~(size_t)127;
static size_t jx_scratch(int w, int h) {
    (void)w;
    (void)h;
    return 128;
} /* nothing is shared any more */
static void jx_init(JxBuilder *b, int w, int h, jx32 zero, void *scratch) {
    (void)scratch;
    b->w = w;
    b->h = h;
    b->n = w * h;
    b->zero = zero;
}
/* CPU memory of one JxLists (not read by the GPU) */
static size_t jx_attach(JxLists *o, int w, int h, int parts, int ids,
                        void *memory) /* ids: 32, or JX_IDS when MBAFF is possible */
{
    jx8 *p = (jx8 *)memory;
    const int n = w * h;
    int i;
    jx32 *t, *f, *c, *cd, *ln;
    JxIntra *in;
    const int line = 3 * w + 32;
    JX_TAKE(t, jx32, 8 * n + 64 * JX_PARTS)
    JX_TAKE(f, jx32, 64 * n) JX_TAKE(c, jx32, JX_PARTS * 4 * ids * JX_KEYS) JX_TAKE(in, JxIntra, n)
        JX_TAKE(cd, jx32, 5 * n) JX_TAKE(ln, jx32, 2 * line * (JX_PARTS + 1)) JX_TAKE(o->cls, jx8, (w + 2) * (h + 1))
            JX_TAKE(o->edgeNo, jx16, n) JX_TAKE(o->base, jx16, JX_MAX_LEVELS * 8)
                JX_TAKE(o->levelCount, jx32, JX_MAX_LEVELS * 8) if (memory) {
        if (parts > h)
            parts = h;
        o->parts = parts;
        o->w = w;
        o->ids = ids;
        o->line = ln + 2 * line * JX_PARTS;
        for (i = 0; i < parts; i++) {
            JxPart *a = o->part + i;
            a->y0 = o->field == 2 ? h / 2 * i / parts * 2 : h * i / parts;
            a->y1 = o->field == 2 ? h / 2 * (i + 1) / parts * 2 : h * (i + 1) / parts;
            a->tmp = t + ((8 * w * a->y0 + 31) & ~31) + 32 * i;
            a->tmpFine = f + 64 * w * a->y0;
            a->counts = c + i * 4 * ids * JX_KEYS;
            a->intra = in + w * a->y0;
            a->code = cd + 5 * w * a->y0;
            a->line = ln + 2 * line * i;
            a->maxWeight = JX_WEIGHTS / parts * (i + 1);
        }
    }
    return (size_t)(p - (jx8 *)memory);
}
static inline int jx_clip(int v, int a, int b) {
    return v < a ? a : v > b ? b : v;
}
static int jx_chroma_qp(int q) {
    static const jx8 t[22] = {29, 30, 31, 32, 32, 33, 34, 34, 35, 35, 36, 36, 37, 37, 37, 38, 38, 38, 39, 39, 39, 39};
    q = jx_clip(q, 0, 51);
    return q < 30 ? q : t[q - 30];
}
/* chroma QP of every QP, per slice */
typedef struct JxSliceTab {
    jx8 c[2][64 + 24];
} JxSliceTab; /* index: QP + bd, content: chroma QP + bd, bd = 6 * depth */
static void jx_slice_tab(JxSliceTab *t, const H264Slice *s, int bd) {
    int q, k;
    for (k = 0; k < 2; k++)
        for (q = -bd; q < 52; q++) {
            const int v = q + s->chroma_qp_offset[k];
            t->c[k][q + bd] = (jx8)((v < 0 ? jx_clip(v, -bd, 0) : jx_chroma_qp(v)) + bd);
        }
}
/* weights of a pair of reference indices, -1 = list not used. Entry: 4 floats luma, 8 chroma, see the shaders */
static const JxWeight *jx_weight(JxPart *t, JxLists *o, const H264Slice *s, const H264FieldWeights *fw, int mode,
                                 int r0, int r1) /* mode: 0, or 1, 2 for macroblocks of field pairs */
{
    JxWeight *w = t->weight[mode] + (r0 + 1) * 33 + r1 + 1;
    const int more = 1 << o->depth; /* offsets are written for 8 bits */
    float f[12];
    int k;
    const int q0 = r0, q1 = r1;
    if (w->stamp == t->stamp)
        return w;
    if (mode) {
        if (r0 >= 0)
            r0 >>= 1;
        if (r1 >= 0)
            r1 >>= 1;
    } /* explicit weights belong to the frame */
    w->stamp = t->stamp;
    w->id = 0;
    w->on = 0;
    for (k = 0; k < 12; k++)
        f[k] = 0;
    if (r0 >= 0 && r1 >= 0) {
        int a[3], c[3], oo[3], sh[3], l;
        if (s->weights == 2) {
            for (k = 0; k < 3; k++) {
                a[k] = mode ? fw->implicit[mode - 1][q0][q1] : s->implicit[r0][r1];
                c[k] = 64 - a[k];
                oo[k] = 0;
                sh[k] = 5;
            }
        } else {
            a[0] = s->luma[0][r0][0];
            c[0] = s->luma[1][r1][0];
            oo[0] = ((s->luma[0][r0][1] + s->luma[1][r1][1]) * more + 1) >> 1;
            sh[0] = s->luma_shift;
            for (l = 0; l < 2; l++) {
                a[1 + l] = s->chroma[0][r0][l][0];
                c[1 + l] = s->chroma[1][r1][l][0];
                oo[1 + l] = ((s->chroma[0][r0][l][1] + s->chroma[1][r1][l][1]) * more + 1) >> 1;
                sh[1 + l] = s->chroma_shift;
            }
        }
#define JX_EVEN(k) (a[k] == 1 << sh[k] && c[k] == 1 << sh[k] && !oo[k])
        w->on = !(JX_EVEN(0) && JX_EVEN(1) && JX_EVEN(2));
        if (!w->on)
            return w;
        f[0] = a[0] / (float)(2 << sh[0]);
        f[1] = c[0] / (float)(2 << sh[0]);
        f[2] = .5f + oo[0];
        f[4] = a[1] / (float)(2 << sh[1]);
        f[5] = c[1] / (float)(2 << sh[1]);
        f[6] = a[2] / (float)(2 << sh[2]);
        f[7] = c[2] / (float)(2 << sh[2]);
        f[8] = .5f + oo[1];
        f[9] = .5f + oo[2];
    } else {
        const int l = r0 < 0, r = l ? r1 : r0, d = 1 << s->luma_shift, e = 1 << s->chroma_shift;
        if (s->weights == 2)
            return w;
        w->on = s->luma[l][r][0] != d || s->luma[l][r][1] || s->chroma[l][r][0][0] != e || s->chroma[l][r][0][1] ||
                s->chroma[l][r][1][0] != e || s->chroma[l][r][1][1];
        if (!w->on)
            return w;
        f[0] = s->luma[l][r][0] / (float)d;
        f[2] = .5f + s->luma[l][r][1] * more;
        f[4] = s->chroma[l][r][0][0] / (float)e;
        f[6] = s->chroma[l][r][1][0] / (float)e;
        f[8] = .5f + s->chroma[l][r][0][1] * more;
        f[9] = .5f + s->chroma[l][r][1][1] * more;
    }
    if (t->nWeight >= t->maxWeight) {
        w->id = JX_NONE;
        return w;
    }
    w->id = (jx16)t->nWeight;
    memcpy(o->weight + 12 * t->nWeight++, f, sizeof f);
    return w;
}

#define JX_KEY(v)                                                                                                      \
    (((v) >> JX_YS & 8) << 4 | ((v) >> JX_YS & 4) >> 1 | ((v) >> JX_XS & 3) << 2 | ((v) >> JX_YS & 3) << 4)
#define JX_RUN(ky, n)                                                                                                  \
    if ((ky) != runKey) {                                                                                              \
        count[runKey] += run;                                                                                          \
        run = 0;                                                                                                       \
        runKey = (ky);                                                                                                 \
    }                                                                                                                  \
    run += n;
#define JX_ITEM(ky, it)                                                                                                \
    {                                                                                                                  \
        const jx32 k_ = (ky);                                                                                          \
        JX_RUN(k_, 1) *tmp++ = k_ << 16 | (it);                                                                        \
    }
#define JX_FOUR(ky, it)                                                                                                \
    {                                                                                                                  \
        const jx32 k_ = (ky), h_ = k_ << 16 | (it);                                                                    \
        JX_RUN(k_, 4) tmp[0] = h_;                                                                                     \
        tmp[1] = h_ + 2;                                                                                               \
        tmp[2] = h_ + 4;                                                                                               \
        tmp[3] = h_ + 6;                                                                                               \
        tmp += 4;                                                                                                      \
    }
/* neighbours a block's level depends on. Intra4x4: the first two modes of an 8x8 block (one byte), then the last two;
 * 128 = no such mode. Intra8x8: jx_need8 */
#define JX_L(m) ((m) != 0 && (m) != 3 && (m) != 7)
#define JX_U(m) ((m) != 1 && (m) != 8)
#define JX_D(m) ((m) >= 4 && (m) <= 6)
#define JX_N01(a, b)                                                                                                   \
    (jx8)((a) > 8 || (b) > 8 ? 128                                                                                     \
                             : (JX_L(a) ? 1 : 0) | (JX_U(a) || JX_U(b) || JX_D(b) ? 2 : 0) |                           \
                                   ((b) == 3 || (b) == 7 ? 4 : 0) | (JX_D(a) ? 8 : 0))
#define JX_N23(a, b) (jx8)((a) > 8 || (b) > 8 ? 128 : JX_L(a) || JX_D(a) ? 1 : 0)
#define JX_ROW16(f, b)                                                                                                 \
    f(0, b), f(1, b), f(2, b), f(3, b), f(4, b), f(5, b), f(6, b), f(7, b), f(8, b), f(9, b), f(10, b), f(11, b),      \
        f(12, b), f(13, b), f(14, b), f(15, b)
#define JX_ALL16(f)                                                                                                    \
    {JX_ROW16(f, 0),  JX_ROW16(f, 1),  JX_ROW16(f, 2),  JX_ROW16(f, 3), JX_ROW16(f, 4),  JX_ROW16(f, 5),               \
     JX_ROW16(f, 6),  JX_ROW16(f, 7),  JX_ROW16(f, 8),  JX_ROW16(f, 9), JX_ROW16(f, 10), JX_ROW16(f, 11),              \
     JX_ROW16(f, 12), JX_ROW16(f, 13), JX_ROW16(f, 14), JX_ROW16(f, 15)}
static const jx8 jx_need01[256] = JX_ALL16(JX_N01), jx_need23[256] = JX_ALL16(JX_N23),
                 jx_need8[9] = {14, 9, 15, 14, 15, 15, 15, 14, 9};
/* which of the four blocks' neighbours exist, by usable neighbour macroblocks (left 1, up 2, up right 4, up left 8).
 * Block 3 has nothing up right */
#define JX_HAVE(b)                                                                                                     \
    (jx16)((((b) & 1) | ((b) >> 1 & 1) * 6 | ((b) & 8)) | (1 | ((b) & 2) | ((b) & 4) | ((b) & 2) << 2) << 4 |          \
           (((b) & 1) | 6 | ((b) & 1) << 3) << 8 | 11 << 12)
static const jx16 jx_have[16] = {JX_HAVE(0),  JX_HAVE(1),  JX_HAVE(2),  JX_HAVE(3), JX_HAVE(4),  JX_HAVE(5),
                                 JX_HAVE(6),  JX_HAVE(7),  JX_HAVE(8),  JX_HAVE(9), JX_HAVE(10), JX_HAVE(11),
                                 JX_HAVE(12), JX_HAVE(13), JX_HAVE(14), JX_HAVE(15)};
/* 0 = done, 3 = a mode that does not exist */
static __attribute__((always_inline)) inline int jx_intra(JxIntra *r, const H264Mb *m, int i, int x, int y, int W,
                                                          int cip, int cq, int ccq) {
    const H264Mb *const L = m - 1, *const U = m - W;
    const int kind = m->kind, slice = m->slice;
    const jx8 *const p = m->u.pred;
    jx32 has = 0, inter = 0, use, n = 0;
    const jx32 md = m->modes & 3, cm = m->modes >> 2 & 3;
#define JX_SIDE(c, n, bit)                                                                                             \
    if ((c) && (n)->slice == slice) {                                                                                  \
        if ((n)->kind)                                                                                                 \
            has |= bit;                                                                                                \
        else if (!cip)                                                                                                 \
            has |= bit, inter |= bit;                                                                                  \
    }
    if (x)
        JX_SIDE(1, L, 1)
        if (y){JX_SIDE(1, U, 2) JX_SIDE(x + 1 < W, U + 1, 4) JX_SIDE(x, U - 1, 8)} use =
            has & ~inter; /* an inter macroblock's level is 0: it does not count */
    if (kind == JX_PCM) {
        r->p0 = m->cell;
        r->p1 = 0;
    } else {
        r->p0 = (jx32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
        r->p1 = (jx32)p[4] << 24 | p[5] << 16 | p[6] << 8 | p[7];
        if (kind == JX_I16x16)
            n = (md != 0 ? use & 1 : 0) | (md != 1 ? (use & 2) * 3 : 0) | (md == 3 ? use & 8 : 0);
        else if (kind == JX_I8x8) {
            if (p[0] > 8 || p[1] > 8 || p[2] > 8 || p[3] > 8)
                return 3;
            n = (jx_need8[p[0]] | jx_need8[p[1]] << 4 | jx_need8[p[2]] << 8 | (jx32)jx_need8[p[3]] << 12) &
                jx_have[use];
        } else {
            const jx32 a = jx_need01[p[0]] | jx_need23[p[1]], b = jx_need01[p[2]] | jx_need23[p[3]],
                       c = jx_need01[p[4]] | jx_need23[p[5]], d = jx_need01[p[6]] | jx_need23[p[7]];
            if ((a | b | c | d) & 128)
                return 3;
            n = (a | b << 4 | c << 8 | d << 12) & jx_have[use];
        }
        n |= ((cm != 2 ? use & 1 : 0) | (cm != 1 ? use & 2 : 0) | (cm == 3 ? use >> 1 & 4 : 0)) << 16;
    }
    r->a = (jx32)i << 16 | cq << 12 | ccq << 8 | (m->modes & 15) << 4 | kind;
    r->need = n | has << 20 | inter << 24;
    return 0;
}
/* 0 = done; else: 1, 2 too many weights, 3 the records make no sense */
static int jx_rows_(const JxBuilder *b, const H264Head *p, const H264Slice *slices, const H264Mb *mbs,
                    const H264Fine *fines, JxLists *o, JxPart *t) {
    const int W = b->w;
    const jx32 zero = b->zero;
    int i = W * t->y0, x, y, l, q, k, slice = -1;
    const H264Mb *m = mbs + i;
    const H264Slice *s = slices;
    JxSliceTab tab;
    jx32 keys[3][2][JX_MAX_REFS];
    const int pairs = p->mbaff, ids = o->ids, S = ids / JX_ID_KINDS;
    const jx32 second = (jx32)ids * JX_KEYS, small_ = 2 * second;
    const H264FieldWeights *fw = 0;
    const int e = W * t->y1, R = W + 2;
    jx32 nf = 0, *tmp = t->tmp, *const count = t->counts;
    jx32 runKey = 0, run = 0; /* runs of equal keys are counted in registers */
    JxIntra *in = t->intra;
    int inter = 0;
    jx32 *t4a = o->t4a + 32 * i, *one = o->t4a + 32 * e, *t4b = o->t4b + 48 * i, *t4d = o->t4b + 48 * e,
         *t8 = o->t8 + 8 * i, *t8dc = o->t8 + 8 * e, *c4dc = o->c4 + 16 * i, *c4 = o->c4 + 16 * e;
    const int bd = 6 * o->depth, qn = 52 + bd, wide = o->depth ? 1 : 0;
    const jx32 dcAt = wide ? 8 : 16; /* more than 8 bits: finished DC values have 32 bits, luma takes 2 cells */
    t->seen[0] = t->seen[1] = t->seen[2] = t->seen[3] = 0;
    t->lists = 1;
    t->nWeight = t->maxWeight - JX_WEIGHTS / o->parts;
    count[0] = 0;
    tab.c[0][0] = 0;
    JX_TICK(0)
    for (y = t->y0; y < t->y1; y++) {
        t->lastRow = (jx32)(in - t->intra);
        {
            jx8 *cls = o->cls + y * R;
            int lastLeft = 0; /* the class byte of x - 1 is written when its right neighbour is known */
            jx32 cl = 8;
            for (x = 0; x < W; x++, i++, m++) {
                const jx32 w0 = *(const jx32 *)m, w3 = *(const jx32 *)&m->coded;
                const int kind = m->kind, fl = m->flags;
                int cq = 0, ccq = 0;
                jx32 quiet = (fl & JX_T8x8) << 3, strong;
                const jx32 blk = (jx32)i * 4;
                (void)w0;
                (void)lastLeft;
                JX_AHEAD(m, 512);
                if (m->slice != slice) {
                    slice = m->slice;
                    if (slice >= p->slices)
                        return 3;
                    s = slices + slice;
                    jx_slice_tab(&tab, s, bd);
                    if (++t->stamp == 0) {
                        memset(t->weight, 0, sizeof t->weight);
                        t->stamp = 1;
                    }
                    fw = p->mbaff ? o->fieldWeights + slice : 0;
                    for (l = 0; l < 2; l++) {
                        if (s->refs[l] > (pairs ? 16 : JX_MAX_REFS))
                            return 3;
                        for (k = 0; k < s->refs[l]; k++) {
                            const jx32 pic = s->ref[l][k];
                            if (pic >= (jx32)(pairs ? S : ids))
                                return 3;
#define JX_SEE(id)                                                                                                     \
    {                                                                                                                  \
        const jx32 d_ = id;                                                                                            \
        if (!(t->seen[d_ >> 5] >> (d_ & 31) & 1)) {                                                                    \
            t->seen[d_ >> 5] |= 1u << (d_ & 31);                                                                       \
            for (q = 0; q < 4; q++)                                                                                    \
                memset(count + ((jx32)q * ids + d_) * JX_KEYS, 0, JX_KEYS * 4);                                        \
        }                                                                                                              \
    }
                            JX_SEE(pic) keys[0][l][k] = pic * JX_KEYS;
                            if (pairs) {
                                int c, z;
                                for (c = 0; c < 2; c++)
                                    for (z = 0; z < 2; z++) {
                                        const jx32 id = (jx32)(S + c * 2 * S) + pic * 2 + (jx32)(c ^ z);
                                        JX_SEE(id) keys[1 + c][l][2 * k + z] = id * JX_KEYS;
                                    }
                            }
                        }
                    }
                    if (s->refs[1])
                        t->lists = 2;
                }
                /* ---- edges of the macroblock that are filtered strongly; everything else about the filter the GPU
                 * finds itself */
                {
                    const int on = s->filter != 1;
                    const H264Mb *const L = m - 1, *const U = m - W;
                    strong = 0;
                    if (on && x && (kind || L->kind) && (s->filter != 2 || L->slice == slice))
                        cl |= 4;
                    if (x)
                        cls[x] = (jx8)cl;
                    else
                        cls[0] = 8;
                    if (on && y && (kind || U->kind) && (s->filter != 2 || U->slice == slice) && !o->field)
                        strong = 2;
                }
                JX_TICK(1) /* ---- residual */
                if (w3 | (fl & (JX_LUMA_DC | JX_CHROMA_DC))) {
                    const jx32 coded = m->coded, cc = m->coded_c, on = m->dconly, rq = m->qp + bd + (kind ? 0 : qn);
                    jx32 cell = m->cell, c = coded, be = rq * 4 | blk << 16;
                    if (rq >= (jx32)qn * 2)
                        return 3;
                    if (fl & JX_T8x8) {
                        be = rq | blk << 16;
                        for (q = 0; c; q++, c >>= 4)
                            if (c & 1) {
                                t8[0] = cell;
                                t8[1] = be + ((jx32)q << 16);
                                t8 += 2;
                                cell += 4;
                            }
                        cq = (coded & 1) | (coded >> 3 & 2) | (coded >> 6 & 4) | (coded >> 9 & 8);
                    } else if (kind == JX_I16x16) {
                        const int dc = fl & JX_LUMA_DC;
                        const jx32 dcell = cell;
                        jx32 z = blk * 4, dv = dc ? dcell * dcAt : zero * dcAt;
                        const jx32 dstep = dc != 0;
                        if (dc)
                            cell += 1 + wide;
                        for (q = 0; q < 4; q++, c >>= 4, be += 65536) {
                            if (!(c & 15)) {
                                if (dc) {
                                    t8dc -= 2;
                                    t8dc[0] = dcell;
                                    t8dc[1] = blk + q;
                                    cq |= 1 << q;
                                }
                                z += 4;
                                dv += dstep * 4;
                                continue;
                            }
                            cq |= 1 << q;
                            {
                                jx32 g = c;
                                for (k = 0; k < 4; k++, g >>= 1, z++, dv += dstep)
                                    if (g & 1) {
                                        if (dc) {
                                            t4d -= 3;
                                            t4d[0] = cell++;
                                            t4d[1] = be + k;
                                            t4d[2] = dv;
                                        } else {
                                            t4a[0] = cell++;
                                            t4a[1] = be + k;
                                            t4a += 2;
                                        }
                                    } else {
                                        t4b[0] = dv;
                                        t4b[1] = z;
                                        t4b += 2;
                                    }
                            }
                        }
                    } else if (c) {
                        jx32 z = blk * 4, d = on;
                        const jx32 zv = zero * dcAt;
#define JX_BLOCK(k)                                                                                                    \
    if (c & 1 << k) {                                                                                                  \
        if (d & 1 << k) {                                                                                              \
            one -= 2;                                                                                                  \
            one[0] = cell++;                                                                                           \
            one[1] = be + k;                                                                                           \
        } else {                                                                                                       \
            t4a[0] = cell++;                                                                                           \
            t4a[1] = be + k;                                                                                           \
            t4a += 2;                                                                                                  \
        }                                                                                                              \
    } else {                                                                                                           \
        t4b[0] = zv;                                                                                                   \
        t4b[1] = z + k;                                                                                                \
        t4b += 2;                                                                                                      \
    }
                        for (q = 1; c; q += q, c >>= 4, d >>= 4, z += 4, be += 65536) {
                            if (!(c & 15))
                                continue;
                            cq |= q;
                            JX_BLOCK(0) JX_BLOCK(1) JX_BLOCK(2) JX_BLOCK(3)
                        }
                    }
                    if (cc | (fl & JX_CHROMA_DC)) {
                        const jx32 add = kind ? 0 : qn,
                                   rows = (tab.c[0][m->qp + bd] + add) << 16 | (tab.c[1][m->qp + bd] + add) << 24;
                        jx32 dcell = zero, u, v, g = cc;
                        if (fl & JX_CHROMA_DC)
                            dcell = cell++;
                        u = cell;
                        v = cell + h264_bits(cc & 15);
                        for (q = 0; q < 4; q++, g >>= 1)
                            if (g & 0x11) {
                                c4 -= 4;
                                c4[0] = g & 1 ? u++ : zero;
                                c4[1] = g & 16 ? v++ : zero;
                                c4[2] = dcell;
                                c4[3] = (blk + q) | rows;
                                ccq |= 1 << q;
                            } else if (dcell != zero) {
                                c4dc[0] = dcell;
                                c4dc[1] = blk + q;
                                c4dc += 2;
                                ccq |= 1 << q;
                            }
                    }
                }
                JX_TICK(2)
                if (!kind) {
                    const int mode = pairs && (fl & JX_FIELD) ? 1 + (y & 1) : 0, n0 = s->refs[0] << (mode != 0),
                              n1 = s->refs[1] << (mode != 0);
                    const jx32(*const refKey)[JX_MAX_REFS] =
                        (const jx32(*)[JX_MAX_REFS])keys[mode]; /* ---- prediction: what the shaders are chosen by;
                                                                   positions and vectors the GPU reads itself */
                    const jx32 r01 = *(const jx32 *)m->u.ref[0], r11 = *(const jx32 *)m->u.ref[1];
                    const jx32 *v0 = (const jx32 *)m->mv[0], *v1 = (const jx32 *)m->mv[1];
                    inter++;
                    if (!(fl & JX_FINE) && r01 == (r01 >> 24) * 0x01010101u && r11 == (r11 >> 24) * 0x01010101u &&
                        !((v0[0] ^ v0[1]) | (v0[0] ^ v0[2]) | (v0[0] ^ v0[3]) | (v1[0] ^ v1[1]) | (v1[0] ^ v1[2]) |
                          (v1[0] ^ v1[3]))) { /* one vector for the whole macroblock */
                        const int r0 = m->u.ref[0][0], r1 = m->u.ref[1][0];
                        const jx32 it = blk * 2;
                        jx32 ky, on = 0;
                        if (r0 >= n0 || r1 >= n1 || (r0 & r1) < 0 || r0 < -1 || r1 < -1)
                            return 3;
                        if (s->weights) {
                            const JxWeight *w = jx_weight(t, o, s, fw, mode, r0, r1);
                            if (w->on) {
                                if (w->id == JX_NONE)
                                    return 2;
                                on = 64;
                                for (q = 0; q < 4; q++)
                                    o->weightOf[blk + q] = w->id;
                            }
                        }
                        if (r1 < 0) {
                            ky = refKey[0][r0] | JX_KEY(v0[0]) | on;
                            if (!cq)
                                JX_FOUR(ky, it) else {
                                    JX_ITEM(ky | (cq & 1), it)
                                    JX_ITEM(ky | (cq >> 1 & 1), it + 2) JX_ITEM(ky | (cq >> 2 & 1), it + 4)
                                        JX_ITEM(ky | cq >> 3, it + 6)
                                }
                        } else {
                            ky = refKey[1][r1] | JX_KEY(v1[0]) | on;
                            if (r0 >= 0) {
                                const jx32 kz = refKey[0][r0] | JX_KEY(v0[0]);
                                JX_FOUR(kz, it) ky += second;
                            }
                            if (!cq)
                                JX_FOUR(ky, it + 1) else {
                                    JX_ITEM(ky | (cq & 1), it + 1)
                                    JX_ITEM(ky | (cq >> 1 & 1), it + 3) JX_ITEM(ky | (cq >> 2 & 1), it + 5)
                                        JX_ITEM(ky | cq >> 3, it + 7)
                                }
                        }
                        if (!cq)
                            quiet = 8;
                    } else {
                        int rs = cq;
                        for (q = 0; q < 4; q++, rs >>= 1) {
                            const int r0 = m->u.ref[0][q], r1 = m->u.ref[1][q];
                            jx32 on = rs & 1;
                            if (r0 >= n0 || r1 >= n1 || (r0 & r1) < 0 || r0 < -1 || r1 < -1)
                                return 3;
                            if (s->weights) {
                                const JxWeight *w = jx_weight(t, o, s, fw, mode, r0, r1);
                                if (w->on) {
                                    if (w->id == JX_NONE)
                                        return 2;
                                    on |= 64;
                                    o->weightOf[blk + q] = w->id;
                                }
                            }
                            if (!(fl & JX_FINE)) {
                                if (r0 >= 0)
                                    JX_ITEM(refKey[0][r0] | JX_KEY(v0[q]) | (r1 < 0 ? on : 0), (blk + q) * 2)
                                    if (r1 >= 0) JX_ITEM((refKey[1][r1] | JX_KEY(v1[q]) | on) + (r0 >= 0 ? second : 0),
                                                         (blk + q) * 2 + 1)
                            } else {
                                if (m->fine >= p->fines)
                                    return 3;
                                for (l = 0; l < 2; l++) {
                                    const int r = l ? r1 : r0;
                                    jx32 ky;
                                    if (r < 0)
                                        continue;
                                    ky = small_ + (refKey[l][r] | (l || r1 < 0 ? on : 0)) + (l && r0 >= 0 ? second : 0);
                                    for (k = 0; k < 4; k++) {
                                        const jx32 v = *(const jx32 *)fines[m->fine]
                                                            .mv[l][(q >> 1) * 8 + (k >> 1) * 4 + (q & 1) * 2 + (k & 1)],
                                                   kf = ky + JX_KEY(v);
                                        t->tmpFine[nf * 2] = kf;
                                        t->tmpFine[nf * 2 + 1] = ((blk + q) * 4 + k) * 2 + l;
                                        nf++;
                                        count[kf]++;
                                    }
                                }
                            }
                        }
                    }
                } else {
                    if (kind > JX_PCM)
                        return 3;
                    if (pairs) {
                        in->a = (jx32)i << 16 | cq << 12 | ccq << 8 | m->modes << 4 | kind;
                        in->need = 0;
                        in->p0 = m->cell;
                    } else if (jx_intra(in, m, i, x, y, W, p->constrained_intra, cq, ccq))
                        return 3;
                    in++;
                }
                JX_TICK(3) cl = quiet | strong;
            }
            cls[W] = (jx8)cl;
            cls[W + 1] = 0;
        }
    }
    count[runKey] += run;
    t->tmpEnd = tmp;
    t->nFine = nf;
    t->nIntra = (jx32)(in - t->intra);
    t->inter = inter;
    i = W * t->y0;
    {
        const jx32 v[8] = {i * 16, (jx32)(one - o->t4a) / 2, i * 24, (jx32)(t4d - o->t4b) / 3,
                           i * 4,  (jx32)(t8dc - o->t8) / 2, i * 8,  (jx32)(c4 - o->c4) / 4},
                   n[8] = {
                       (jx32)(t4a - o->t4a) / 2 - v[0], e * 16 - v[1], (jx32)(t4b - o->t4b) / 2 - v[2], e * 16 - v[3],
                       (jx32)(t8 - o->t8) / 2 - v[4],   e * 4 - v[5],  (jx32)(c4dc - o->c4) / 2 - v[6], e * 4 - v[7]};
        for (k = 0; k < 8; k++) {
            t->first[k] = v[k];
            t->count[k] = n[k];
        }
    }
    return 0;
}
static void jx_rows(const JxBuilder *b, const H264Head *p, const H264Slice *slices, const H264Mb *mbs,
                    const H264Fine *fines, JxLists *o, int part) {
    JxPart *t = o->part + part;
    t->error = jx_rows_(b, p, slices, mbs, fines, o, t);
}
#define JX_BIT(v, b) ((int)((v) << (31 - (b))) >> 31) /* -1 or 0 */
#define JX_MOST(v, a)                                                                                                  \
    {                                                                                                                  \
        const int t_ = (a) - (v);                                                                                      \
        v += t_ & ~(t_ >> 31);                                                                                         \
    }
/* the serial part of intra prediction: level and place of every block, edge records. No records are read, only JxIntra.
 * 0 = done */
static int jx_levels(const JxBuilder *b, JxLists *o) {
    const int W = b->w, line = 3 * W + 32;
    jx32 *const count = o->levelCount;
    jx16 *const base = o->base;
    jx32 ne = 0, n0, k;
    int a, l, maxLevel = 0;
    jx32 u = 0, c = 0, ub;
    if (o->inter)
        memset(o->edgeNo, 255, (size_t)b->n * 2);
    for (a = 0; a < o->parts; a++) {
        const JxPart *const t = o->part + a;
        const JxIntra *r = t->intra;
        jx32 *d = t->code;
        int l1 = 0, l3 = 0, lc = 0, row = -1, first = 0;
        int *now_ = 0, *up = 0, *nowC = 0, *upC = 0; /* levels of the macroblock on the left, of the rows above */
        for (n0 = t->nIntra; n0; n0--, r++, d += 5) {
            const jx32 need = r->need, kind = r->a & 7, i = r->a >> 16;
            int x, v0, v1, v2, v3, vc, hi;
            JX_AHEAD(r, 256);
            JX_AHEAD(d, 256);
            if ((int)i >= first + W || row < 0) {
                row = (int)i / W;
                first = row * W;
                now_ = (int *)o->line + (row & 1) * line + 8;
                up = (int *)o->line + (~row & 1) * line + 8;
                nowC = now_ + 2 * W + 8;
                upC = up + 2 * W + 8;
            }
            x = (int)i - first;
            /* neighbours that are not there, in another slice or inter have no bit in need; so what stands in the row
             * above for them does not matter */
            if (need >> 24) {
                const jx32 e = need >> 24;
                if (e & 1 && o->edgeNo[i - 1] == JX_NONE) {
                    o->edge[ne] = i - 1;
                    o->edgeNo[i - 1] = (jx16)ne++;
                }
                if (e & 2 && o->edgeNo[i - W] == JX_NONE) {
                    o->edge[ne] = i - W;
                    o->edgeNo[i - W] = (jx16)ne++;
                }
                if (e & 4 && o->edgeNo[i - W + 1] == JX_NONE) {
                    o->edge[ne] = i - W + 1;
                    o->edgeNo[i - W + 1] = (jx16)ne++;
                }
                if (e & 8 && o->edgeNo[i - W - 1] == JX_NONE) {
                    o->edge[ne] = i - W - 1;
                    o->edgeNo[i - W - 1] = (jx16)ne++;
                }
            }
            {
                const int u2 = up[2 * x], u3 = up[2 * x + 1], uc = upC[x];
                vc = lc & JX_BIT(need, 16);
                JX_MOST(vc, uc & JX_BIT(need, 17)) JX_MOST(vc, upC[x - 1] & JX_BIT(need, 18)) vc++;
                v0 = l1 & JX_BIT(need, 0);
                JX_MOST(v0, u2 & JX_BIT(need, 1))
                JX_MOST(v0, u3 & JX_BIT(need, 2)) JX_MOST(v0, up[2 * x - 1] & JX_BIT(need, 3)) if (kind <= JX_I8x8) {
                    jx32 *p0, *p1, *p2, *p3, c0, c1, c2, c3;
                    v0++;
                    v1 = v0 & JX_BIT(need, 4);
                    JX_MOST(v1, u3 & JX_BIT(need, 5))
                    JX_MOST(v1, up[2 * x + 2] & JX_BIT(need, 6)) JX_MOST(v1, u2 & JX_BIT(need, 7)) v1++;
                    v2 = l3 & JX_BIT(need, 8);
                    JX_MOST(v2, v0 & JX_BIT(need, 9))
                    JX_MOST(v2, v1 & JX_BIT(need, 10)) JX_MOST(v2, l1 & JX_BIT(need, 11)) v2++;
                    v3 = v2 & JX_BIT(need, 12);
                    JX_MOST(v3, v1 & JX_BIT(need, 13)) JX_MOST(v3, v0 & JX_BIT(need, 15)) v3++;
                    hi = v0;
                    JX_MOST(hi, v1) JX_MOST(hi, v2) JX_MOST(hi, v3) JX_MOST(hi, vc) if (hi > maxLevel) {
                        if (hi >= JX_MAX_LEVELS)
                            return 3;
                        memset(count + (maxLevel + 1) * 8, 0, (size_t)(hi - maxLevel) * 32);
                        maxLevel = hi;
                    }
                    /* all counters are read before one is written: equal levels are added up here, not by waiting for
                     * the store */
                    {
                        const jx32 k0 = (jx32)v0 * 8 + kind - 1, k1 = (jx32)v1 * 8 + kind - 1,
                                   k2 = (jx32)v2 * 8 + kind - 1, k3 = (jx32)v3 * 8 + kind - 1, kc = (jx32)vc * 8 + 4;
                        jx32 cc;
                        p0 = count + k0;
                        p1 = count + k1;
                        p2 = count + k2;
                        p3 = count + k3;
                        c0 = *p0;
                        c1 = *p1;
                        c2 = *p2;
                        c3 = *p3;
                        cc = count[kc];
                        c1 += k1 == k0;
                        c2 += (k2 == k0) + (k2 == k1);
                        c3 += (k3 == k0) + (k3 == k1) + (k3 == k2);
                        d[0] = k0 << 16 | c0;
                        d[1] = k1 << 16 | c1;
                        d[2] = k2 << 16 | c2;
                        d[3] = k3 << 16 | c3;
                        d[4] = kc << 16 | cc;
                        *p0 = c0 + 1;
                        *p1 = c1 + 1;
                        *p2 = c2 + 1;
                        *p3 = c3 + 1;
                        count[kc] = cc + 1;
                    }
                }
                else {
                    jx32 k0, kc, c0, cc;
                    if (kind == JX_PCM)
                        v0 = vc = 1;
                    else {
                        JX_MOST(v0, l3 & JX_BIT(need, 0)) v0++;
                    }
                    hi = v0;
                    JX_MOST(hi, vc)
                    if (hi > maxLevel) {
                        if (hi >= JX_MAX_LEVELS)
                            return 3;
                        memset(count + (maxLevel + 1) * 8, 0, (size_t)(hi - maxLevel) * 32);
                        maxLevel = hi;
                    }
                    k0 = (jx32)v0 * 8 + kind - 1;
                    kc = (jx32)vc * 8 + (kind == JX_PCM ? 5 : 4);
                    c0 = count[k0];
                    cc = count[kc];
                    count[k0] = c0 + 1;
                    count[kc] = cc + 1;
                    c0 = k0 << 16 | c0 * 4;
                    d[0] = c0;
                    d[1] = c0 + 1;
                    d[2] = c0 + 2;
                    d[3] = c0 + 3;
                    d[4] = kc << 16 | cc;
                    v1 = v2 = v3 = v0;
                }
            }
            now_[2 * x] = v2;
            now_[2 * x + 1] = v3;
            nowC[x] = vc;
            l1 = v1;
            l3 = v3;
            lc = vc;
        }
    }
    JX_TICK(5)
    for (l = 1; l <= maxLevel; l++) {
        JxLevel *v = o->level + l - 1;
        const jx32 *const n = count + l * 8;
        const jx32 n4 = n[0], n8 = n[1], n16 = n[2], np = n[3], nc = n[4], ncp = n[5];
        jx16 *const z = base + l * 8;
        v->luma[0][0] = u;
        v->luma[0][1] = n4;
        z[0] = (jx16)u;
        u += n4;
        v->luma[1][0] = u;
        v->luma[1][1] = n8;
        z[1] = (jx16)u;
        u += n8;
        if (n16 | np)
            u = (u + 3) & ~3u;
        v->luma[2][0] = u;
        v->luma[2][1] = n16 * 4;
        z[2] = (jx16)u;
        u += n16 * 4;
        v->luma[3][0] = u;
        v->luma[3][1] = np * 4;
        z[3] = (jx16)u;
        u += np * 4;
        v->chroma[0][0] = c * 4;
        v->chroma[0][1] = nc * 4;
        z[4] = (jx16)c;
        c += nc;
        v->chroma[1][0] = c * 4;
        v->chroma[1][1] = ncp * 4;
        z[5] = (jx16)c;
        c += ncp;
    }
    ub = (u + 3) & ~3u;
    o->levels = maxLevel;
    o->nUnit = ub;
    o->nCunit = c;
    if (ub + (jx32)o->inter * 4 > (jx32)b->n * 4 + 4096 || ub + (jx32)o->inter * 4 >= JX_NONE)
        return 3; /* no number outside the buffers */
    o->edgeUnits = (int)ub;
    o->edgeCunits = (int)c;
    o->nEdge = ne;
    for (k = 0, a = 0; a < o->parts; a++) {
        o->part[a].intraBefore = k;
        k += o->part[a].nIntra;
    }
    o->nPlaceY = k * 4;
    return 0;
}
/* the units of one piece's intra macroblocks: numbers of the neighbours, places. Reads the last row of the piece above
 * (its codes, finished in jx_merge) */
static void jx_units(JxLists *o, int part) {
    const JxPart *const t = o->part + part;
    const int W = o->w, line = 3 * W + 32;
    const jx16 *const base = o->base, *const edgeNo = o->edgeNo;
    const jx32 zeroBlock = o->zero, ub = (jx32)o->edgeUnits, c0 = (jx32)o->edgeCunits;
    const JxIntra *r = t->intra;
    const jx32 *d = t->code;
    jx32 n;
    jx32 *pl = o->placeY + 4 * t->intraBefore, *pc = o->placeC + t->intraBefore;
    int row = -1, first = 0;
    jx32 *now_ = 0, *up = 0, *nowC = 0, *upC = 0;
    jx32 l1 = 0, l3 = 0, lc = 0;
    if (!t->nIntra)
        return;
#define JX_NUMBER(c) (base[(c) >> 16] + ((c) & 0xFFFF))
    if (part) {
        const JxPart *const v = t - 1;
        jx32 k;
        jx32 *const q = t->line + (v->y1 - 1 & 1) * line + 8, *const qc = q + 2 * W + 8;
        for (k = v->lastRow; k < v->nIntra; k++) {
            const int x = (int)(v->intra[k].a >> 16) - (v->y1 - 1) * W;
            const jx32 *const e = v->code + 5 * k;
            q[2 * x] = JX_NUMBER(e[2]);
            q[2 * x + 1] = JX_NUMBER(e[3]);
            qc[x] = JX_NUMBER(e[4]);
        }
    }
    for (n = t->nIntra; n; n--, r++, d += 5) {
        const jx32 a = r->a, need = r->need, i = a >> 16, blk = i * 4, kind = a & 7;
        const jx32 e0 = d[0], e1 = d[1], e2 = d[2], e3 = d[3], e4 = d[4], n0 = JX_NUMBER(e0), n1 = JX_NUMBER(e1),
                   n2 = JX_NUMBER(e2), n3 = JX_NUMBER(e3), nc = JX_NUMBER(e4);
        jx32 u2, u3, uc, ur, dl, dc;
        int x;
        JX_AHEAD(r, 256);
        JX_AHEAD(d, 256);
        if ((int)i >= first + W || row < 0) {
            row = (int)i / W;
            first = row * W;
            now_ = t->line + (row & 1) * line + 8;
            up = t->line + (~row & 1) * line + 8;
            nowC = now_ + 2 * W + 8;
            upC = up + 2 * W + 8;
        }
        x = (int)i - first;
        u2 = up[2 * x];
        u3 = up[2 * x + 1];
        ur = up[2 * x + 2];
        dl = up[2 * x - 1];
        uc = upC[x];
        dc = upC[x - 1];
        if (need >> 24) {
            const jx32 e = need >> 24;
            jx32 q;
            if (e & 1) {
                q = edgeNo[i - 1];
                l1 = ub + q * 4 + 1;
                l3 = l1 + 2;
                lc = c0 + q;
            }
            if (e & 2) {
                q = edgeNo[i - W];
                u2 = ub + q * 4 + 2;
                u3 = u2 + 1;
                uc = c0 + q;
            }
            if (e & 4)
                ur = ub + edgeNo[i - W + 1] * 4 + 2;
            if (e & 8) {
                q = edgeNo[i - W - 1];
                dl = ub + q * 4 + 3;
                dc = c0 + q;
            }
        }
        { /* no neighbour: exactly JX_NONE. What was read for it can be anything (the memory is never cleared), so its
             upper half must go too */
#define JX_PICK(v, m) v = ((v ^ JX_NONE) & (m)) ^ JX_NONE
            const jx32 A = (jx32)JX_BIT(need, 20), B = (jx32)JX_BIT(need, 21), C = (jx32)JX_BIT(need, 22),
                       D = (jx32)JX_BIT(need, 23);
            JX_PICK(l1, A);
            JX_PICK(l3, A);
            JX_PICK(lc, A);
            JX_PICK(u2, B);
            JX_PICK(u3, B);
            JX_PICK(uc, B);
            JX_PICK(ur, C);
            JX_PICK(dl, D);
            JX_PICK(dc, D);
        }
        if (kind <= JX_I8x8) {
            jx32 *const q0 = o->unit + 4 * n0, *const q1 = o->unit + 4 * n1, *const q2 = o->unit + 4 * n2,
                        *const q3 = o->unit + 4 * n3;
            const jx32 p0 = r->p0, p1 = r->p1;
            const jx32 z0 = zeroBlock + ((blk - zeroBlock) & (jx32)JX_BIT(a, 12)),
                       z1 = zeroBlock + ((blk + 1 - zeroBlock) & (jx32)JX_BIT(a, 13)),
                       z2 = zeroBlock + ((blk + 2 - zeroBlock) & (jx32)JX_BIT(a, 14)),
                       z3 = zeroBlock + ((blk + 3 - zeroBlock) & (jx32)JX_BIT(a, 15));
            jx32 m0, m1, m2, m3;
            if (kind == JX_I8x8) {
                m0 = p0 >> 24;
                m1 = p0 >> 16 & 255;
                m2 = p0 >> 8 & 255;
                m3 = p0 & 255;
            } else { /* four modes of 4 bits, second of a byte on top -> four bytes, first one lowest */
#define JX_MODES(h) (((h) >> 8 & 15) | ((h) >> 4 & 0xF00) | ((h) << 16 & 0xF0000) | ((h) << 20 & 0xF000000))
                m0 = JX_MODES(p0 >> 16);
                m1 = JX_MODES(p0);
                m2 = JX_MODES(p1 >> 16);
                m3 = JX_MODES(p1);
            }
            q0[0] = u2 | l1 << 16;
            q0[1] = u3 | dl << 16;
            q0[2] = m0;
            q0[3] = z0;
            q1[0] = u3 | n0 << 16;
            q1[1] = ur | u2 << 16;
            q1[2] = m1;
            q1[3] = z1;
            q2[0] = n0 | l3 << 16;
            q2[1] = n1 | l1 << 16;
            q2[2] = m2;
            q2[3] = z2;
            q3[0] = n1 | n2 << 16;
            q3[1] = JX_NONE | n0 << 16;
            q3[2] = m3;
            q3[3] = z3;
        } else {
            jx32 *const q = o->unit + 4 * n0;
            if (kind == JX_PCM)
                q[0] = r->p0;
            else {
                q[0] = u2 | u3 << 16;
                q[1] = l1 | l3 << 16;
                q[2] = dl | blk << 16;
                q[3] = (a >> 4 & 3) | (a >> 12 & 15) << 16;
            }
        }
        {
            jx32 *const q = o->cunit + 4 * nc;
            if (kind == JX_PCM)
                q[0] = r->p0;
            else {
                q[0] = lc | uc << 16;
                q[1] = dc | i << 16;
                q[2] = (a >> 6 & 3) | (a >> 8 & 15) << 16;
                q[3] = 0;
            }
        }
        pl[0] = n0 | blk << 16;
        pl[1] = n1 | (blk + 1) << 16;
        pl[2] = n2 | (blk + 2) << 16;
        pl[3] = n3 | (blk + 3) << 16;
        pl += 4;
        *pc++ = nc | i << 16;
        now_[2 * x] = n2;
        now_[2 * x + 1] = n3;
        nowC[x] = nc;
        l1 = n1;
        l3 = n3;
        lc = nc;
    }
}
/* all pieces are done: draws of the prediction, dependency levels and places of the intra blocks, classes of the loop
 * filter */
/* frames with macroblock pairs (MBAFF) aren't taken */
static int jx_pairs(JxBuilder *b, const H264Head *p, const H264Mb *mbs, JxLists *o) {
    (void)b;
    (void)p;
    (void)mbs;
    (void)o;
    return 3;
}
static int jx_merge(JxBuilder *b, const H264Head *p, const H264Mb *mbs, JxLists *o) {
    const int W = b->w, H = b->h, N = b->n, parts = o->parts;
    int x, y, k, a, fine, pass, g, r_;
    jx32 seen[4] = {0, 0, 0, 0}, n0, k2, id;
    const jx32 ids = (jx32)o->ids;
    (void)p;
    (void)mbs;
    JX_TICK(0)
    o->zero = (jx32)(o->field == 1 ? 2 * N : N) *
              6; /* the block of zeros lies behind the residual of a FRAME, also for a field */
    o->intra = o->inter = 0;
    o->lists = 1;
    o->nItem = o->nFine = 0;
    o->lumaDraws[0] = o->lumaDraws[1] = o->chromaDraws[0] = o->chromaDraws[1] = 0;
    for (a = 0; a < parts; a++) {
        const JxPart *t = o->part + a;
        if (t->error)
            return t->error;
        o->inter += t->inter;
        o->intra += t->nIntra;
        seen[0] |= t->seen[0];
        seen[1] |= t->seen[1];
        seen[2] |= t->seen[2];
        seen[3] |= t->seen[3];
        if (t->lists == 2)
            o->lists = 2;
        o->nItem += (jx32)(t->tmpEnd - t->tmp);
        o->nFine += t->nFine;
    }
    if (o->intra + o->inter != N)
        return 3;
    for (fine = 0; fine < 2; fine++) {
        jx32 at = 0;
        if (fine ? !o->nFine : !o->nItem)
            continue;
        for (pass = 0; pass < o->lists; pass++)
            for (id = 0; id < ids; id++) {
                const jx32 base = ((jx32)(fine * 2 + pass) * ids + id) * JX_KEYS;
                jx32 *cnt[JX_PARTS];
                int nc = 0;
                if (!(seen[id >> 5] >> (id & 31) & 1))
                    continue;
                for (a = 0; a < parts; a++)
                    if (o->part[a].seen[id >> 5] >> (id & 31) & 1)
                        cnt[nc++] = o->part[a].counts + base;
                for (g = 0; g < 4; g++) { /* g: chroma phase, weighted = one chroma draw */
                    const jx32 from = at;
                    for (k2 = (jx32)g * 64; k2 < (jx32)g * 64 + 64; k2++) {
                        const jx32 first = at;
                        if (!(k2 & 3)) {
                            jx32 any = 0;
                            for (a = 0; a < nc; a++) {
                                const jx32 *const q = cnt[a] + k2;
                                any |= q[0] | q[1] | q[2] | q[3];
                            }
                            if (!any) {
                                k2 += 3;
                                continue;
                            }
                        }
                        for (a = 0; a < nc; a++) {
                            jx32 *const q = cnt[a] + k2;
                            n0 = *q;
                            *q = at;
                            at += n0;
                        }
                        if (at != first) {
                            const jx32 kk = k2 & 63, u = fine || !(kk >> 2) ? 1 : 4;
                            JxDraw *d;
                            if (o->lumaDraws[pass] >= 8192)
                                return 3;
                            d = o->luma[pass] + o->lumaDraws[pass]++;
                            d->shader = fine * 512 + (kk >> 2) * 32 + (g >> 1) * 16 + (kk >> 1 & 1) * 8 + pass * 4 +
                                        (kk & 1) * 2 + (g & 1);
                            d->first = first * u;
                            d->count = (at - first) * u;
                            d->pic = id;
                        }
                    }
                    if (at != from) {
                        JxDraw *d = o->chroma[pass] + o->chromaDraws[pass]++;
                        d->shader = 1024 + fine * 8 + (g >> 1) * 4 + pass * 2 + (g & 1);
                        d->first = from;
                        d->count = at - from;
                        d->pic = id;
                    }
                }
            }
    }
    JX_TICK(4) o->nUnit = o->nCunit = o->nEdge = o->nPlaceY = 0;
    o->levels = 0;
    if (p->mbaff)
        return jx_pairs(b, p, mbs, o);
    if (o->intra && (r_ = jx_levels(b, o)) != 0)
        return r_;
    JX_TICK(6) /* ---- loop filter: the entries of the GPU's table of macroblocks (one more column on the left, one more
                  row at the bottom), by class */
#ifndef JX_NO_FAST /* only the whole-picture filter (fast/) needs it */
    {
        jx32 cn[JX_CLASSES], at = 0, run2 = 0, key = 0;
        const int G = W + 1, R = W + 2;
        memset(cn, 0, sizeof cn);
        memset(o->cls + H * R, 8, R);
        for (y = 0; y <= H; y++) {
            jx8 *r = o->cls + y * R;
            const jx8 *up = y ? r - R : 0;
            for (x = 0; x < G; x++) {
                const jx32 c = r[x] | (up ? (up[x] & 8) >> 3 : 1);
                r[x] = (jx8)c;
                if (c != key) {
                    cn[key] += run2;
                    run2 = 0;
                    key = c;
                }
                run2++;
            }
        }
        cn[key] += run2;
        for (k = 0; k < JX_CLASSES; k++) {
            o->kind[k][0] = at;
            o->kind[k][1] = cn[k];
            at += cn[k];
            cn[k] = o->kind[k][0];
        }
        key = o->cls[0];
        at = cn[key];
        for (y = 0; y <= H; y++) {
            const jx8 *r = o->cls + y * R;
            const jx32 id2 = (jx32)(y * G);
            for (x = 0; x < G; x++) {
                const jx32 c = r[x];
                if (c != key) {
                    cn[key] = at;
                    key = c;
                    at = cn[key];
                }
                o->order[at++] = (jx16)(id2 + x);
            }
        }
    }
#endif
    JX_TICK(7) return 0;
}
/* after jx_merge, for every piece, any thread, at the same time */
static void jx_finish(JxLists *o, int part) {
    JxPart *t = o->part + part;
    const jx32 *a = t->tmp, *const e = t->tmpEnd;
    jx16 *const z = o->item;
    jx32 k;
    if (a < e) {
        jx32 key = a[0] >> 16, at = t->counts[key];
        for (; a < e; a++) {
            const jx32 v = *a, k3 = v >> 16;
            if (k3 != key) {
                t->counts[key] = at;
                key = k3;
                at = t->counts[key];
            }
            z[at++] = (jx16)v;
        }
    }
    for (k = 0; k < t->nFine; k++)
        o->fineItem[t->counts[t->tmpFine[k * 2]]++] = t->tmpFine[k * 2 + 1];
    if (o->intra && o->field != 2)
        jx_units(o, part);
}
static int jx_build(JxBuilder *b, const H264Head *p, const H264Slice *slices, const H264Mb *mbs, const H264Fine *fines,
                    JxLists *o) {
    int i, r;
    for (i = 0; i < o->parts; i++)
        jx_rows(b, p, slices, mbs, fines, o, i);
    r = jx_merge(b, p, mbs, o);
    if (r)
        return r;
    for (i = 0; i < o->parts; i++)
        jx_finish(o, i);
    return 0;
}
/* scale tables: rows of 16 floats: luma intra QP' 0..qn-1 (qn = 52 for 8 bits, 64 for 10), inter, Cb intra, inter, Cr
 * intra, inter; then 8x8 flat (8 floats a row, intra, inter), 8x8 general (64) */
enum { JX_SCALE8 = 6 * 64 * 16, JX_SCALE8W = JX_SCALE8 + 128 * 8, JX_SCALE_FLOATS = JX_SCALE8W + 128 * 64 };
static void jx_scale(const H264Head *p, float *t, int qn) {
    static const jx8 V4[6][3] = {{10, 13, 16}, {11, 14, 18}, {13, 16, 20}, {14, 18, 23}, {16, 20, 25}, {18, 23, 29}},
                     V8[6][6] = {{20, 18, 32, 19, 25, 24}, {22, 19, 35, 21, 28, 26}, {26, 23, 42, 24, 33, 31},
                                 {28, 25, 45, 26, 35, 33}, {32, 28, 51, 30, 40, 38}, {36, 32, 58, 34, 46, 43}},
                     order[6] = {0, 3, 1, 4, 2, 5};
    int i, q, r, c;
    for (i = 0; i < 6; i++)
        for (q = 0; q < qn; q++)
            for (c = 0; c < 4; c++)
                for (r = 0; r < 4; r++)
                    t[(i * qn + q) * 16 + c * 4 + r] = (float)((p->scaling ? p->scale4[order[i]][r * 4 + c] : 16) *
                                                                   V4[q % 6][(r & 1) + (c & 1) == 0 ? 0
                                                                             : (r & c & 1)          ? 2
                                                                                                    : 1]
                                                               << q / 6) /
                                                       16;
    for (i = 0; i < 2; i++)
        for (q = 0; q < qn; q++) {
            static const jx8 ord[8] = {0, 3, 4, 0, 1, 5, 2, 0};
            for (c = 0; c < 8; c++)
                t[JX_SCALE8 + (i * qn + q) * 8 + c] = (float)(16 * V8[q % 6][ord[c]] << q / 6) / 64;
            for (c = 0; c < 8; c++)
                for (r = 0; r < 8; r++) {
                    const int a = r & 3, b = c & 3,
                              n = !a && !b                             ? 0
                                  : (a & b & 1)                        ? 1
                                  : a == 2 && b == 2                   ? 2
                                  : (!a && (b & 1)) || ((a & 1) && !b) ? 3
                                  : (!a && b == 2) || (a == 2 && !b)   ? 4
                                                                       : 5;
                    t[JX_SCALE8W + (i * qn + q) * 64 + c * 8 + r] =
                        (float)((p->scaling ? p->scale8[i][r * 8 + c] : 16) * V8[q % 6][n] << q / 6) / 64;
                }
        }
}
#endif
