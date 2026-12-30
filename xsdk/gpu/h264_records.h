/*
 * H.264 on the graphics chip: what the processor (bitstream, prediction of vectors and modes) hands on, in macroblock
 * order: an H264Mb a macroblock, an H264Cell for each block with coefficients, an H264Fine for a macroblock with
 * vectors below 8x8, an H264Slice a slice and one H264Head.
 *
 * From xenon/gpu/records.h of https://github.com/GOffrier-DEV/FFmpeg (d53f852), used here under FFmpeg's licence, the
 * LGPL 2.1 or later, with its author's permission (2026-12-30).
 */
#ifndef JX_H264_RECORDS_H
#define JX_H264_RECORDS_H
#include <stdint.h>
typedef int8_t h264_s8;
typedef uint8_t h264_u8;
typedef int16_t h264_s16;
typedef uint16_t h264_u16;
typedef uint32_t h264_u32;
typedef int32_t h264_s32;
#define JX_ALIGN(n)

enum { JX_INTER = 0, JX_I4x4 = 1, JX_I8x8 = 2, JX_I16x16 = 3, JX_PCM = 4 }; /* H264Mb.kind */
enum {
    JX_T8x8 = 1,
    JX_SKIP = 2,
    JX_FINE = 4,
    JX_LUMA_DC = 8,
    JX_CHROMA_DC = 16,
    JX_FIELD = 32 /* MBAFF: macroblock of a field pair */
};                /* H264Mb.flags */
enum {
    JX_NO_REF = 0xFF,
    JX_CELLS_PER_MB = 27 /* 26 with 8 bits */,
    JX_CHUNK_CELLS = 4096,
    JX_MAX_REFS = 32,
    JX_MAX_SLICES = 256
};

/* Blocks are numbered in DECODING ORDER (6.4.3) everywhere: bit b = 4x4 block b, 8x8 block b >> 2. */
typedef struct H264Mb {
    h264_u8 kind;   /*  0 */
    h264_u8 flags;  /*  1 */
    h264_s8 qp;     /*  2  QPY. Skipped or without residual: the QP that is valid there (the filter needs it). PCM: 0 */
    h264_u8 modes;  /*  3  bits 0-1 Intra16x16PredMode (V H DC plane), bits 2-3 intra_chroma_pred_mode (DC H V plane) */
    h264_u16 slice; /*  4  index into the picture's slices */
    h264_u16 spare; /*  6  0 */
    h264_u32
        cell; /*  8  number of the macroblock's first cell, counted over the whole pool. Undefined if it has none */
    h264_u16 coded;  /* 12  luma blocks that have a cell, i.e. a level other than 0 (8x8 transform: all four bits of a
                        coded 8x8 block). Also used by the loop filter */
    h264_u8 coded_c; /* 14  chroma AC blocks that have a cell: bits 0-3 Cb, 4-7 Cr */
    h264_u8 spare1;  /* 15  0 */
    union {          /* 16 */
        h264_s8 ref[2][4]; /*     inter: refIdxL0, refIdxL1 per 8x8 block, -1 = list not used */
        h264_u8 pred[8]; /*     I4x4: Intra4x4PredMode 0..8 of block b in bits 4 * (b & 1) of byte b >> 1; I8x8: byte q
                            = mode of 8x8 block q */
    } u;
    h264_u16 dconly; /* 24  luma blocks whose cell has only its first value (never with JX_T8x8 or I16x16: 0 there) */
    h264_u16 spare2; /* 26  0 */
    h264_u32 fine;   /* 28  with JX_FINE: number of the H264Fine entry */
    h264_s16 mv[2][4][2]; /* 32  inter: vector x, y in quarter samples per list and 8x8 block. UNUSED LIST: 0, 0. Intra:
                             not read */
} H264Mb;                 /* 64  */

/* One 4x4 block of coefficients, transposed: value 4 * column + row (as FFmpeg's scan tables put it). An 8x8 block:
   four cells in a row, value 8 * column + row. LEVELS, not multiplied by anything (exception: DC cells). Unused
   positions 0. */
typedef struct H264Cell {
    h264_s16 v[16];
} H264Cell;

/* Order of a macroblock's cells, without gaps:
     1. JX_LUMA_DC:   one cell, only I16x16: 16 DC values AFTER inverse transform and scaling (8.5.10), v[b] = block b
   in decoding order
     2. luma            one cell per bit in `coded`, ascending; 8x8 transform: four cells per 8x8 block. I16x16: v[0] =
   0
     3. JX_CHROMA_DC: one cell: v[0..3] Cb, v[4..7] Cr AFTER inverse transform and scaling (8.5.11.2), blocks 0..3;
   v[8..15] = 0
     4. chroma AC       one cell per bit in `coded_c`, ascending; v[0] = 0
     JX_PCM instead:  12 cells = 384 bytes: 256 Y, 64 Cb, 64 Cr, rows from top to bottom */

/* Macroblocks with sub-macroblock partitions below 8x8, or direct blocks without direct_8x8_inference: all vectors,
 * raster order. */
typedef struct H264Fine {
    h264_s16 mv[2][16][2];
} H264Fine;

typedef struct H264Slice {
    h264_u8 type;                     /* 0 P, 1 B, 2 I */
    h264_u8 filter;                   /* disable_deblocking_filter_idc: 0 on, 1 off, 2 not across slice borders */
    h264_s8 alpha, beta;              /* FilterOffsetA, FilterOffsetB (twice the syntax elements) */
    h264_s8 chroma_qp_offset[2];      /* Cb, Cr */
    h264_u8 weights;                  /* 0 none, 1 explicit, 2 implicit */
    h264_u8 luma_shift, chroma_shift; /* log2 of the explicit weights' denominators */
    h264_u8 refs[2];                  /* entries used in each list */
    h264_u8 pad[5];
    h264_u8 ref[2][JX_MAX_REFS];                 /* library picture number of each reference index */
    h264_s16 luma[2][JX_MAX_REFS][2];            /* explicit: weight, offset (default: 1 << shift, 0) */
    h264_s16 chroma[2][JX_MAX_REFS][2][2];       /* explicit: Cb weight, offset, Cr weight, offset */
    h264_s16 implicit[JX_MAX_REFS][JX_MAX_REFS]; /* implicit: w0 for (refIdxL0, refIdxL1), -64..128; w1 = 64 - w0. Only
                                                    the entries in use */
} H264Slice;

/* MBAFF with weighted_bipred_idc 2, one per slice: the implicit weights w0 of macroblocks in field pairs, made from the
   POCs of the fields. [0] macroblocks of the top field, [1] of the bottom field; then refIdxL0, refIdxL1 as they stand
   in the bitstream for field macroblocks */
typedef struct H264FieldWeights {
    h264_s16 implicit[2][JX_MAX_REFS][JX_MAX_REFS];
} H264FieldWeights;

typedef struct H264Head {      /* not "H264Picture": FFmpeg has that name */
    h264_u8 target;            /* library picture number to decode into */
    h264_u8 structure;         /* 3 = frame. Others: refused in version 1 */
    h264_u8 constrained_intra; /* constrained_intra_pred_flag */
    h264_u8 scaling;           /* 1 = the lists below are used, 0 = flat 16 */
    h264_u16 slices;           /* entries in the slice array */
    h264_u8 mbaff;             /* 1 = frame with macroblock pairs (MbaffFrameFlag), structure is 3 then. */
    h264_u8 pad;               /* 0 */
    h264_u32 fines;            /* entries in the H264Fine array */
    h264_u8 scale4[6][16]; /* weightScale4x4 for Intra Y, Cb, Cr, Inter Y, Cb, Cr, raster order (row * 4 + column) */
    h264_u8 scale8[2][64]; /* weightScale8x8 for Intra Y, Inter Y, raster order */
} H264Head;

/* sizes both compilers must agree on */
typedef char h264_check_mb[sizeof(H264Mb) == 64 ? 1 : -1];
typedef char h264_check_cell[sizeof(H264Cell) == 32 ? 1 : -1];
typedef char h264_check_fine[sizeof(H264Fine) == 128 ? 1 : -1];

/* number of cells of a macroblock */
static inline int h264_bits(unsigned v) {
    v = v - (v >> 1 & 0x5555);
    v = (v & 0x3333) + (v >> 2 & 0x3333);
    v = (v + (v >> 4)) & 0x0F0F;
    return (v + (v >> 8)) & 31;
}
static inline int h264_cells(const H264Mb *m) {
    return m->kind == JX_PCM
               ? 12
               : !!(m->flags & JX_LUMA_DC) + h264_bits(m->coded) + !!(m->flags & JX_CHROMA_DC) + h264_bits(m->coded_c);
}
/* the same for more than 8 bits per sample: the finished DC values have 32 bits (luma 2 cells, chroma still 1), I_PCM
 * 24 cells of 16 bit samples */
static inline int h264_cells_deep(const H264Mb *m) {
    return m->kind == JX_PCM ? 24 : h264_cells(m) + !!(m->flags & JX_LUMA_DC);
}
#endif
