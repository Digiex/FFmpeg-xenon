// What the shaders of hevc_*.py read for a picture, made from its records (hevc_records.h): entries, a kind of shader after the
// other. Plain C that any thread can run, FFmpeg's own best of all.
#ifndef HEVC_LISTS_H
#define HEVC_LISTS_H
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "hevc_records.h"

enum {
	HX_PAD = 16,            // samples a plane has more on the left and right, and luma above and below
	HX_CHROMA_ROWS = 8,     // chroma above and below
	HX_COLUMNS = 7,         // kinds of columns' shaders, then of a block's last one, those once more to add to the picture
	HX_LAST = 14,
	HX_RESIDUAL = HX_COLUMNS + 2 * HX_LAST,
	HX_MOTION = 20,         // kinds of a plane; for luma, chroma, both with weights, then the small ones
	HX_SMALL = 4 * HX_MOTION,
	HX_PREDICT = HX_SMALL + 4,
	HX_INTRA = 19,
	HX_PLACE = 12,          // luma: copied, bands, four classes of edges; the same for chroma
	HX_WEIGHT_ROWS = 2048,
};

// Why a picture has no lists.
enum { HX_NO_MEMORY = 1, HX_FULL, HX_GAPS, HX_WALLS, HX_WEIGHTS, HX_REFERENCE };

typedef struct {
	uint32_t first, end;    // of records
} HxSpan;

enum { HX_UNITS, HX_TRANSFORMS, HX_INTRAS, HX_SPANNED };

typedef struct {
	HevcHead head;
	const HevcSlice *slices;
	const HevcSao (*saos)[3];
	const HevcUnit *units;
	const HevcTransform *transforms;
	const HevcIntra *intras;
	uint32_t unit_count, transform_count, intra_count;
	// Where the records lie in pieces among other pictures', those instead of the counts, in the order of coding.
	const HxSpan *spans[HX_SPANNED];
	uint32_t span_counts[HX_SPANNED];
} HxRecords;

// The records of a kind a piece at a time: for (HxWalk w = { 0 }; hx_walk(&w, r, HX_UNITS);) from w.first to w.end.
typedef struct {
	uint32_t next, first, end;
} HxWalk;

static inline bool hx_walk(HxWalk *w, const HxRecords *r, int kind)
{
	const HxSpan whole = { 0, kind == HX_UNITS ? r->unit_count : kind == HX_TRANSFORMS ? r->transform_count : r->intra_count };
	if (w->next == (r->spans[kind] ? r->span_counts[kind] : 1))
		return false;
	const HxSpan *const s = r->spans[kind] ? &r->spans[kind][w->next] : &whole;
	w->first = s->first;
	w->end = s->end;
	w->next++;
	return true;
}

typedef struct {
	uint32_t at, count;     // the first entry's dword, and how many
} HxRun;

typedef struct {
	int across, down;       // blocks of 8x8
	uint32_t luma_pitch, chroma_pitch, luma_first, cb_first, cr_first;  // bytes: a frame's rows, and each plane's first sample
	volatile uint32_t *memory;
	uint32_t limit, used;   // dwords
	volatile float *weights;
	int weight_rows;
	uint32_t *owner;        // of each block of 8x8 that one unit covers, the unit + 1
	HxRun residual[HX_RESIDUAL], predict[HX_PREDICT], place[HX_PLACE];
	HxRun (*intra)[HX_INTRA];   // a level's, from 1
	int levels, level_limit;
	uint16_t row_of[HEVC_RECORD_SLICES][2][HEVC_RECORD_REFS];   // of weights
} HxLists;

static inline void hx_close(HxLists *l)
{
	free(l->owner);
	free(l->intra);
	memset(l, 0, sizeof(*l));
}

// memory: limit dwords; weights: HX_WEIGHT_ROWS * 8.
static inline bool hx_open(HxLists *l, int width, int height, volatile uint32_t *memory, uint32_t limit, volatile float *weights)
{
	memset(l, 0, sizeof(*l));
	l->across = width / 8;
	l->down = height / 8;
	l->memory = memory;
	l->limit = limit;
	l->weights = weights;
	l->owner = malloc(l->across * l->down * sizeof(*l->owner));
	return l->owner != NULL;
}

// Room for the entries counted in runs, which get their places; words: each kind's.
static inline bool hx_room(HxLists *l, HxRun *runs, int kinds, const uint8_t *words)
{
	for (int k = 0; k < kinds; k++) {
		runs[k].at = l->used;
		l->used += runs[k].count * words[k];
		runs[k].count = 0;
	}
	return l->used <= l->limit;
}

static inline volatile uint32_t *hx_next(HxLists *l, HxRun *run, int words)
{
	return l->memory + run->at + run->count++ * words;
}

// The element a 4x4 cell of a plane begins with, x and y in cells; chroma's have 1 << 24 with them.
static inline uint32_t hx_cell(const HxLists *l, int plane, int x, int y)
{
	if (!plane)
		return 16 * l->across * (y >> 1) + 8 * x + 4 * (y & 1);
	return 1u << 24 | (16 * l->across * l->down + 8 * (l->across * y + x) + 4 * (plane - 1));
}

static inline int hx_clamp(int v, int low, int high)
{
	return v < low ? low : v > high ? high : v;
}

// --- residual

// The kind of a transform's columns, or -1, and of its last shader without those before it.
static inline void hx_transform_kinds(const HevcTransform *t, int *columns, int *last)
{
	static const uint8_t log2_of[9] = { 0, 0, 1, 0, 2, 0, 0, 0, 3 };
	const int log2 = HEVC_WHERE_LOG2(t->where);
	*columns = -1;
	if (t->where & HEVC_DC_ONLY)
		*last = log2 > 2 && !(t->where >> 22 & 3) ? 13 : 12;
	else if (log2 == 2)
		*last = t->where >> 24 & 3;
	else if (log2 == 3)
		*last = t->rows == 1 ? 3 : 4;
	else {
		int count = 0;
		while (count < 8 && t->rows >> 4 * count)
			count++;
		*columns = log2 == 4 ? 0 : 3;
		*last = (log2 == 4 ? 5 : 8) + log2_of[count];
	}
}

static inline int hx_residual(HxLists *l, const HxRecords *r)
{
	static const uint8_t log2_of[9] = { 0, 0, 1, 0, 2, 0, 0, 0, 3 };
	static const uint8_t words[HX_RESIDUAL] = { 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 2, 2 };
	const int bits = r->head.bits;
	memset(l->residual, 0, sizeof(l->residual));
	for (int pass = 0; pass < 2; pass++) {
		for (HxWalk w = { 0 }; hx_walk(&w, r, HX_TRANSFORMS);) for (uint32_t n = w.first; n < w.end; n++) {
			const HevcTransform *const t = &r->transforms[n];
			const int size = 4 << (t->where >> 20 & 3), plane = t->where >> 22 & 3, x = t->where & 1023, y = t->where >> 10 & 1023;
			int columns, last;
			hx_transform_kinds(t, &columns, &last);
			HxRun *const end = &l->residual[HX_COLUMNS + last + (t->where & HEVC_OF_INTRA ? 0 : HX_LAST)];
			if (last >= 12) {
				const int step = last == 13 ? 2 : 1, points = (size / 4 / step) * (size / 4 / step);
				if (!pass) {
					end->count += points;
					continue;
				}
				const int first = ((int32_t)t->cell * 64 + 64) >> 7, value = (first * 64 + (1 << (19 - bits))) >> (20 - bits);
				for (int j = 0; j < size / 4; j += step)
					for (int i = 0; i < size / 4; i += step) {
						volatile uint32_t *const to = hx_next(l, end, 2);
						to[0] = value + 32768;
						to[1] = hx_cell(l, plane, x + i, y + j);
					}
				continue;
			}
			if (columns < 0) {
				if (!pass) {
					end->count++;
					continue;
				}
				volatile uint32_t *const to = hx_next(l, end, 2);
				to[0] = t->cell;
				to[1] = hx_cell(l, plane, x, y);
				continue;
			}
			uint32_t cell = t->cell;
			for (int i = 0; i < 8 && t->rows >> 4 * i; i++) {
				const int count = t->rows >> 4 * i & 15;
				HxRun *const run = &l->residual[columns + log2_of[count]];
				if (!pass) {
					run->count++;
					continue;
				}
				volatile uint32_t *const to = hx_next(l, run, 2);
				to[0] = cell;
				to[1] = hx_cell(l, plane, x + i, y);
				cell += count;
			}
			if (!pass) {
				end->count += size / 4;
				continue;
			}
			for (int j = 0; j < size / 4; j++)
				*hx_next(l, end, 1) = hx_cell(l, plane, x, y + j);
		}
		if (!pass && !hx_room(l, l->residual, HX_RESIDUAL, words))
			return HX_FULL;
	}
	return 0;
}

// --- motion

static inline void hx_weight_row(HxLists *l, int row, int luma, int luma_offset, int luma_shift, const int16_t (*chroma)[2], int chroma_shift, int bits)
{
	volatile float *const to = l->weights + 8 * row;
	const float more = 1 << (bits - 8);
	to[0] = luma / (float)(1 << (luma_shift + 14 - bits));
	to[1] = luma_offset * more + 0.5f;
	for (int c = 0; c < 2; c++) {
		to[2 + 2 * c] = chroma[c][0] / (float)(1 << (chroma_shift + 14 - bits));
		to[3 + 2 * c] = chroma[c][1] * more + 0.5f;
	}
	to[6] = to[7] = 0;
}

enum { HX_ROW_LATER = 0xFFFF };

// The row of a unit's reference, made when the first asks for it; row 0 has no weights. -1 without room.
static inline int hx_weights_of(HxLists *l, const HxRecords *r, int slice, int list, int i)
{
	const HevcSlice *const s = &r->slices[slice];
	const int16_t *const a = s->luma[list][i], (*const c)[2] = s->chroma[list][i];
	const int one = 1 << s->luma_shift, chroma_one = 1 << s->chroma_shift;
	uint16_t *const row = &l->row_of[slice][list][i];
	if (*row != HX_ROW_LATER)
		return *row;
	if (!(r->head.flags & (s->type ? HEVC_HEAD_WEIGHTS_P : HEVC_HEAD_WEIGHTS_B))
		|| (a[0] == one && !a[1] && c[0][0] == chroma_one && !c[0][1] && c[1][0] == chroma_one && !c[1][1]))
		return *row = 0;
	if (l->weight_rows == HX_WEIGHT_ROWS)
		return -1;
	hx_weight_row(l, l->weight_rows, a[0], a[1], s->luma_shift, c, s->chroma_shift, r->head.bits);
	return *row = l->weight_rows++;
}

// Where a reference is read for a block at x, y of luma (chroma: that plane's samples), and which filters it takes.
static inline uint32_t hx_reference(const HxLists *l, const HxRecords *r, const uint32_t *frame_at, const HevcUnit *u, int list, int chroma, int x, int y,
	bool both, uint32_t *how)
{
	const int log2 = 2 + chroma, before = chroma ? 1 : 3, far = chroma ? 6 : 12;
	const int fx = u->mv[list][0] & ((1 << log2) - 1), fy = u->mv[list][1] & ((1 << log2) - 1);
	// So far out every sample is the border's.
	const int px = hx_clamp(x + (u->mv[list][0] >> log2), -far, (r->head.width >> chroma) + before) - (fx || both ? before : 0) + HX_PAD;
	const int py = hx_clamp(y + (u->mv[list][1] >> log2), -far, (r->head.height >> chroma) + before) - (fy || both ? before : 0);
	const uint32_t pitch = chroma ? l->chroma_pitch : l->luma_pitch, first = (chroma ? l->cb_first : l->luma_first) - 2 * HX_PAD;
	const int row = chroma ? 4 : 0;
	*how = (row + fx) << 8 | (px & 1) << 15 | (row + fy);
	return frame_at[u->ref[list]] + (int)(first + py * (int)pitch) / 4 + (px >> 1);
}

static inline int hx_class(const HevcUnit *u, int list, int chroma)
{
	const int most = chroma ? 7 : 3;
	return (u->mv[list][0] & most ? 1 : 0) | (u->mv[list][1] & most ? 2 : 0);
}

// A unit's kind for a plane, without weights.
static inline int hx_motion_kind(const HevcUnit *u, int chroma)
{
	const int first = u->ref[0] == HEVC_NO_PICTURE;
	if (first || u->ref[1] == HEVC_NO_PICTURE)
		return hx_class(u, first, chroma);
	return 4 + hx_class(u, 0, chroma) + 4 * hx_class(u, 1, chroma);
}

static inline uint32_t hx_rows(const HxLists *l, const HevcUnit *u)
{
	const uint32_t a = l->row_of[u->slice][0][u->index & 15], b = l->row_of[u->slice][1][u->index >> 4];
	if (u->ref[0] == HEVC_NO_PICTURE)
		return b;
	return u->ref[1] == HEVC_NO_PICTURE ? a : a | b << 16;
}

static inline void hx_write_motion(HxLists *l, const HxRecords *r, const uint32_t *frame_at, HxRun *run, const HevcUnit *u, int chroma, int x, int y,
	uint32_t where, int words, bool both)
{
	volatile uint32_t *const to = hx_next(l, run, words);
	uint32_t at[2] = { 0, 0 }, how[2] = { 0, 0 };
	int count = 0;
	for (int list = 0; list < 2; list++)
		if (u->ref[list] != HEVC_NO_PICTURE) {
			at[count] = hx_reference(l, r, frame_at, u, list, chroma, x, y, both, &how[count]);
			count++;
		}
	to[0] = at[0];
	to[1] = at[1];
	to[2] = where;
	to[3] = how[0] << 16 | how[1];
	if (words == 5)
		to[4] = hx_rows(l, u);
}

static inline int hx_motion(HxLists *l, const HxRecords *r, const uint32_t *frame_at)
{
	const int blocks = l->across * l->down;
	static const int16_t none[2][2] = { { 1, 0 }, { 1, 0 } };
	uint8_t words[HX_PREDICT];
	hx_weight_row(l, 0, 1, 0, 0, none, 0, r->head.bits);
	l->weight_rows = 1;
	memset(l->row_of, 0xFF, r->head.slices * sizeof(l->row_of[0]));
	for (int k = 0; k < HX_PREDICT; k++)
		words[k] = k < 2 * HX_MOTION ? 4 : 5;
	memset(l->predict, 0, sizeof(l->predict));
	memset(l->owner, 0, blocks * sizeof(*l->owner));
	for (int pass = 0; pass < 2; pass++) {
		for (HxWalk w = { 0 }; hx_walk(&w, r, HX_UNITS);) for (uint32_t n = w.first; n < w.end; n++) {
			const HevcUnit *const u = &r->units[n];
			const int x0 = u->where & 1023, y0 = u->where >> 10 & 1023, x1 = x0 + (u->where >> 20 & 15) + 1, y1 = y0 + (u->where >> 24 & 15) + 1;
			const int bx0 = (x0 + 1) >> 1, by0 = (y0 + 1) >> 1, bx1 = x1 >> 1, by1 = y1 >> 1;
			const int whole = bx1 > bx0 && by1 > by0 ? (bx1 - bx0) * (by1 - by0) : 0, rest = (x1 - x0) * (y1 - y0) - 4 * whole;
			const int two = u->ref[0] != HEVC_NO_PICTURE && u->ref[1] != HEVC_NO_PICTURE;
			if (!pass) {
				for (int list = 0; list < 2; list++)
					if (u->ref[list] != HEVC_NO_PICTURE) {
						if (frame_at[u->ref[list]] == UINT32_MAX)
							return HX_REFERENCE;
						if (hx_weights_of(l, r, u->slice, list, u->index >> 4 * list & 15) < 0)
							return HX_WEIGHTS;
					}
				if (whole) {
					const int weighted = hx_rows(l, u) ? 2 * HX_MOTION : 0;
					l->predict[weighted + hx_motion_kind(u, 0)].count += whole;
					l->predict[weighted + HX_MOTION + hx_motion_kind(u, 1)].count += whole;
					for (int y = by0; y < by1; y++)
						for (int x = bx0; x < bx1; x++)
							l->owner[y * l->across + x] = n + 1;
				}
				l->predict[HX_SMALL + two].count += rest;
				l->predict[HX_SMALL + 2 + two].count += rest;
				continue;
			}
			for (int y = y0; y < y1 && rest; y++)
				for (int x = x0; x < x1; x++) {
					if (whole && x >> 1 >= bx0 && x >> 1 < bx1 && y >> 1 >= by0 && y >> 1 < by1)
						continue;
					hx_write_motion(l, r, frame_at, &l->predict[HX_SMALL + two], u, 0, 4 * x, 4 * y, hx_cell(l, 0, x, y), 5, true);
					// In elements of two samples.
					const uint32_t cell = hx_cell(l, 1, x >> 1, y >> 1) & 0xFFFFFF;
					hx_write_motion(l, r, frame_at, &l->predict[HX_SMALL + 2 + two], u, 1, 2 * x, 2 * y, 2 * (cell + 2 * (y & 1)) + (x & 1), 5, true);
				}
		}
		if (!pass && !hx_room(l, l->predict, HX_PREDICT, words))
			return HX_FULL;
	}
	// Whole blocks in the picture's order, which is the memory's.
	for (int b = 0, y = 0; y < l->down; y++)
		for (int x = 0; x < l->across; x++, b++) {
			if (!l->owner[b])
				continue;
			const HevcUnit *const u = &r->units[l->owner[b] - 1];
			const int weighted = hx_rows(l, u) ? 2 * HX_MOTION : 0, count = weighted ? 5 : 4;
			hx_write_motion(l, r, frame_at, &l->predict[weighted + hx_motion_kind(u, 0)], u, 0, 8 * x, 8 * y, b, count, false);
			hx_write_motion(l, r, frame_at, &l->predict[weighted + HX_MOTION + hx_motion_kind(u, 1)], u, 1, 4 * x, 4 * y, b, count, false);
		}
	return 0;
}

// --- intra

enum { HX_RESIDUAL_FIRST = 1, HX_RESIDUAL_SECOND = 2, HX_NO_CORNER = 4, HX_NOTHING = 8 };

static inline int hx_intra_kind(const HevcHead *head, const HevcIntra *b)
{
	const int log2 = HEVC_WHERE_LOG2(b->where), mode = b->where >> 24 & 63;
	const bool straight = mode == 10 || mode == 26;
	if (b->where >> 22 & 1)
		return mode == 0 ? 15 : mode == 1 ? 14 + log2 : straight ? 14 : 13;
	if (log2 == 2)
		return mode == 0 ? 2 : mode == 1 ? 3 : straight ? 1 : 0;
	const bool strong = log2 == 5 && head->flags & HEVC_HEAD_STRONG;
	if (mode == 0)
		return strong ? 9 : 8;
	if (mode == 1)
		return 7 + log2;
	if (straight)
		return 7;
	const int a = abs(mode - 26), c = abs(mode - 10), near = a < c ? a : c;
	return near <= (log2 == 3 ? 7 : log2 == 4 ? 1 : 0) ? 4 : strong ? 6 : 5;
}

static inline int hx_intra(HxLists *l, const HxRecords *r)
{
	static const int8_t angles[35] = { 0, 0, 32, 26, 21, 17, 13, 9, 5, 2, 0, -2, -5, -9, -13, -17, -21, -26, -32, -26, -21, -17, -13, -9, -5, -2, 0, 2, 5, 9,
		13, 17, 21, 26, 32 };
	l->levels = r->head.levels;
	if (!l->levels)
		return 0;
	if (l->levels > l->level_limit) {
		free(l->intra);
		l->level_limit = l->levels + l->levels / 2;
		if (!(l->intra = malloc(l->level_limit * sizeof(*l->intra)))) {
			l->level_limit = 0;
			return HX_NO_MEMORY;
		}
	}
	memset(l->intra, 0, l->levels * sizeof(*l->intra));
	for (HxWalk w = { 0 }; hx_walk(&w, r, HX_INTRAS);) for (uint32_t n = w.first; n < w.end; n++) {
		const HevcIntra *const b = &r->intras[n];
		const int log2 = HEVC_WHERE_LOG2(b->where), side = b->where >> 22 & 1 || log2 == 2 ? 1 << (log2 - 2) : 1 << (log2 - 3);
		l->intra[b->level - 1][hx_intra_kind(&r->head, b)].count += side * side;
	}
	for (int i = 0; i < l->levels; i++)
		for (int k = 0; k < HX_INTRA; k++) {
			l->intra[i][k].at = l->used;
			l->used += 4 * l->intra[i][k].count;
			l->intra[i][k].count = 0;
		}
	if (l->used > l->limit)
		return HX_FULL;
	for (HxWalk w = { 0 }; hx_walk(&w, r, HX_INTRAS);) for (uint32_t n = w.first; n < w.end; n++) {
		const HevcIntra *const b = &r->intras[n];
		const int log2 = HEVC_WHERE_LOG2(b->where), size = 1 << log2, chroma = b->where >> 22 & 1, mode = b->where >> 24 & 63, unit = chroma ? 2 : 4;
		const int step = chroma || size == 4 ? 4 : 8, corner = b->where >> 30 & 1, angle = angles[mode];
		if ((b->left & (b->left + 1u)) || (b->up & (b->up + 1u)))
			return HX_GAPS;
		const int left = __builtin_popcount(b->left) * unit, up = __builtin_popcount(b->up) * unit;
		int low = -left, high = up, flags = b->residual;
		if (!corner) {
			if (!left && !up)
				flags |= HX_NOTHING;
			else if (!left)
				low = 1;
			else if (!up)
				high = -1;
			else
				flags |= HX_NO_CORNER;
		}
		const uint32_t ends = (64 + low) | (64 + high) << 8 | (32 + angle) << 16 | (uint32_t)(mode >= 18) << 24;
		const uint32_t inverse = mode == 0 ? 8192 / size : angle < 0 ? (8192 - angle / 2) / -angle : 0;
		HxRun *const run = &l->intra[b->level - 1][hx_intra_kind(&r->head, b)];
		for (int y = 0; y < size; y += step)
			for (int x = 0; x < size; x += step) {
				volatile uint32_t *const to = hx_next(l, run, 4);
				to[0] = HEVC_WHERE_X(b->where) | HEVC_WHERE_Y(b->where) << 16;
				to[1] = x | y << 8 | size << 16 | (uint32_t)flags << 24;
				to[2] = ends;
				to[3] = inverse;
			}
	}
	return 0;
}

// --- the frame

static inline int hx_place(HxLists *l, const HxRecords *r)
{
	static const uint8_t words[HX_PLACE] = { 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
	const int shift = r->head.log2_ctb - 3, blocks = (l->across + (1 << shift) - 1) >> shift;
	const bool sao = r->head.flags & HEVC_HEAD_SAO;
	memset(l->place, 0, sizeof(l->place));
	for (int pass = 0; pass < 2; pass++) {
		for (int y = 0; y < l->down; y++)
			for (int at = 0; at < blocks; at++) {
				const HevcSao *const s = r->saos[(y >> shift) * blocks + at];
				const int first = at << shift, end = first + (1 << shift) < l->across ? first + (1 << shift) : l->across;
				for (int c = 0; c < 3; c++) {
					const int kind = !sao || !s[c].type ? 0 : s[c].type == 1 ? 1 : 2 + s[c].place;
					HxRun *const run = &l->place[(c ? HX_PLACE / 2 : 0) + kind];
					if (!pass) {
						if (kind > 1 && s[c].walls)
							return HX_WALLS;
						run->count += c ? (end - first + 1) / 2 : end - first;
						continue;
					}
					for (int x = first; x < end; x += c ? 2 : 1)
						*hx_next(l, run, 1) = x | (uint32_t)(y | (c == 2 ? 0x8000 : 0)) << 16;
				}
			}
		if (!pass && !hx_room(l, l->place, HX_PLACE, words))
			return HX_FULL;
	}
	return 0;
}

// frame_at: a frame's first dword from where the shaders' stream begins, by its number in the records, UINT32_MAX for none.
// 0, or why not.
static inline int hx_build(HxLists *l, const HxRecords *r, const uint32_t *frame_at)
{
	int error;
	l->used = 0;
	if (!(error = hx_residual(l, r)) && !(error = hx_motion(l, r, frame_at)) && !(error = hx_intra(l, r)))
		error = hx_place(l, r);
	return error;
}
#endif
