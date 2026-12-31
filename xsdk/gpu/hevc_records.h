/*
 * HEVC on the graphics chip: what the processor (bitstream, prediction of vectors and modes) hands on for a picture, in
 * the order of coding but for the edges, which go in rows. 4:2:0, 8 to 12 bits. Words are in the machine's own order.
 *
 * This file is part of FFmpeg, under its licence, the LGPL 2.1 or later.
 */
#ifndef HEVC_RECORDS_H
#define HEVC_RECORDS_H
#include <stdint.h>

enum { HEVC_RECORD_SLICES = 256, HEVC_RECORD_REFS = 16, HEVC_NO_PICTURE = 0xFF };
enum { HEVC_LUMA_ACROSS, HEVC_LUMA_DOWN, HEVC_CHROMA_ACROSS, HEVC_CHROMA_DOWN, HEVC_EDGE_LISTS };

/* HevcHead.flags */
enum {
    HEVC_HEAD_SAO         = 1,  /* some block has it */
    HEVC_HEAD_STRONG      = 2,  /* strong_intra_smoothing_enabled_flag */
    HEVC_HEAD_SKIPS       = 4,  /* transform_skip_enabled_flag */
    HEVC_HEAD_CONSTRAINED = 8,  /* constrained_intra_pred_flag; the blocks' masks have it already */
    HEVC_HEAD_WEIGHTS_P   = 16, /* weighted_pred_flag */
    HEVC_HEAD_WEIGHTS_B   = 32, /* weighted_bipred_flag */
    HEVC_HEAD_WALLS       = 64  /* some HevcSao.walls isn't 0 */
};

typedef struct HevcHead {
    uint16_t width, height; /* in samples, whole smallest coding blocks */
    uint8_t target;         /* number of the picture to make */
    uint8_t bits;           /* a sample's */
    uint8_t log2_ctb;
    uint8_t flags;
    uint16_t slices;
    uint16_t levels;        /* the highest HevcIntra.level */
    uint32_t edges[HEVC_EDGE_LISTS]; /* how many, one list after the other */
} HevcHead;

/* A prediction unit. */
typedef struct HevcUnit {
    uint32_t where;     /* bits 0-9 x, 10-19 y, 20-23 width - 1, 24-27 height - 1, all in 4 luma samples */
    uint8_t ref[2];     /* pictures' numbers, HEVC_NO_PICTURE for a list not used */
    uint8_t index;      /* the lists' indices, list 0's in the low half: for the weights */
    uint8_t slice;
    int16_t mv[2][2];   /* x, y in quarter samples; 0 for a list not used */
} HevcUnit;

/* Where a transform or intra block is: bits 0-9 x, 10-19 y, in 4 samples of its own plane, 20-21 log2 of its size - 2 */
#define HEVC_WHERE(x, y, log2_size) ((uint32_t)(x) >> 2 | (uint32_t)(y) >> 2 << 10 | (uint32_t)((log2_size) - 2) << 20)
#define HEVC_WHERE_X(where) (((where) & 1023) * 4)
#define HEVC_WHERE_Y(where) (((where) >> 10 & 1023) * 4)
#define HEVC_WHERE_LOG2(where) (((where) >> 20 & 3) + 2)

enum { HEVC_DCT, HEVC_DST, HEVC_SKIP };     /* bits 24-25 of HevcTransform.where: the transform; SKIP: none */
#define HEVC_DC_ONLY (1u << 26)            /* with HEVC_DCT alone */
#define HEVC_OF_INTRA (1u << 27)            /* of a block with intra prediction */

/* A transform block with coefficients other than 0. */
typedef struct HevcTransform {
    uint32_t where;     /* and bits 22-23 the plane, 24-27 above */
    uint32_t cell;      /* number of its first HevcCell; with HEVC_DC_ONLY the one coefficient, an int32_t */
    uint32_t rows;      /* for each column of 4x4 groups, four bits from the lowest on: how many of its groups have
                           cells, from the top on. Column after column, the cells follow each other. 1, 2, 4 or 8, and so is
                           the number of columns that have any: what is empty among them has cells of zeros. In a block of
                           8x8 it is one cell or all four */
} HevcTransform;

/* 4x4 coefficients, scaled (8.6.4.2), row * 4 + column. */
typedef struct HevcCell {
    int16_t v[16];
} HevcCell;

/* An intra block's prediction. Those of Cb and Cr are the same and have one record. */
typedef struct HevcIntra {
    uint32_t where;     /* and bit 22 for chroma, 24-29 the mode, 30 whether the sample left of and above it is there */
    uint16_t left, up;  /* which samples beside and above it are there, twice its size, from its corner on; a bit for 4
                           luma or 2 chroma samples */
    uint16_t level;     /* from 1. What it needs is there once the blocks of lower levels are whole, with their residuals,
                           and everything that isn't intra */
    uint16_t residual;  /* 1: a transform block belongs to it; for Cr 2 */
} HevcIntra;

/* An edge's 4 lines to filter. Bits 0-18 are its place, luma (or the chroma plane, for chroma) x and y of its first
 * sample right of or below it:
 *   ACROSS (the edge is upright)  x / 8 in bits 0-8, y / 4 in 9-18
 *   DOWN   (the edge lies)        x / 4 in bits 0-9, y / 8 in 10-18
 * Luma: beta in 19-25, tc in 26-30. Chroma: Cb's tc in 19-23, Cr's in 24-28, 0 for none. Both as for 8 bits: the filter
 * multiplies them by 1 << (bits - 8). */
typedef uint32_t HevcEdge;

/* Sample adaptive offset of a coding tree block's plane. */
typedef struct HevcSao {
    uint8_t type;       /* 0 none, 1 bands, 2 edges */
    uint8_t place;      /* the first band, or the edges' class */
    int8_t offset[4];   /* bands: of the 4 from the first on; edges: of the categories 1 to 4 */
    uint8_t walls;      /* the blocks around it whose samples it must not look at (their slice or tile is on its own): bit 0
                           the one above and left, then above, above and right, left, right, below and left, below, below
                           and right. A sample that would isn't changed. Only with HEVC_HEAD_WALLS */
    uint8_t pad;
} HevcSao;

typedef struct HevcSlice {
    uint8_t type;                       /* 0 B, 1 P, 2 I */
    uint8_t luma_shift, chroma_shift;   /* log2 of the weights' denominators */
    uint8_t pad;
    int16_t luma[2][HEVC_RECORD_REFS][2];       /* weight, offset (as for 8 bits) */
    int16_t chroma[2][HEVC_RECORD_REFS][2][2];  /* Cb's and Cr's */
} HevcSlice;

typedef char hevc_check_unit[sizeof(HevcUnit) == 16 ? 1 : -1];
typedef char hevc_check_transform[sizeof(HevcTransform) == 12 ? 1 : -1];
typedef char hevc_check_intra[sizeof(HevcIntra) == 12 ? 1 : -1];
typedef char hevc_check_sao[sizeof(HevcSao) == 8 ? 1 : -1];
#endif
