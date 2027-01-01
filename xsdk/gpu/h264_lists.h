/*
 * Turns a picture's records (h264_records.h) into the lists the shaders read: the residual's blocks by kind, the intra
 * blocks by dependency level, the partitions to predict by shader and reference. No samples and no coefficients here.
 *
 * From xenon/gpu/lists.h of https://github.com/GOffrier-DEV/FFmpeg (d53f852), used here under FFmpeg's licence, the
 * LGPL 2.1 or later, with its author's permission (2026-12-30). Rewritten for the layouts of this folder's shaders: the
 * residual's lists, the scale tables, the weights and the way the levels are found are theirs; the lists of partitions
 * are not. Frames of 8-bit 4:2:0 without macroblock pairs or fields only.
 *
 * Everything on the GPU's side is in one order, the packed one: a macroblock's four 8x8 blocks, each with its 4x4 blocks
 * top left, bottom left, top right, bottom right, each of four rows of four samples. A row of four is an element: 64 of
 * luma a macroblock, 32 of chroma (for each 8x8 block four rows of Cb, then four of Cr).
 */
#ifndef H264_LISTS_H
#define H264_LISTS_H
#include "h264_records.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

enum {
	JX_MAX_LEVELS = 1024,
	JX_WEIGHTS = 4096,
	JX_PICTURES = 64,       // what a reference may be numbered
	JX_REFERENCES = 32,     // and how many of them one picture may use
	JX_LUMA_KEYS = 5 << 6,  // what is done with the prediction (JX_PLAIN, ...), fraction (y, x), alignment
	JX_CHROMA_KEYS = 5 << 2,  // the same, alignment (0 for vectors below 8x8)
	JX_GROUPS = 4,          // of draws: the pass, and whether vectors are below 8x8
	JX_MAX_DRAWS = 8192,
	// Around a picture, repeated samples: vectors point at most this far out of it.
	JX_LUMA_PAD = 32,
	JX_CHROMA_PAD = 16,
};

// What a shader does with its prediction. The first two are the whole of it; the others add the residual where the target
// has JX_SOME, and those with weights read them: the second reference's are averaged with what the first wrote.
enum { JX_PLAIN, JX_RESIDUAL, JX_WEIGHTED, JX_AVERAGE, JX_WEIGHTED_AVERAGE };
enum { JX_SOME = 1 << 20, JX_SAME = 0, JX_MEAN = 1 };  // weights 0 and 1: none, and the plain average

// What jx_build can return, and what to do then. JX_FULL: give it jx_list_bytes of memory by jx_place, and build again.
enum { JX_TOO_MANY_WEIGHTS = 2, JX_WRONG = 3, JX_NO_MEMORY = 4, JX_FULL = 5 };

enum { JX_T4, JX_T4ONE, JX_T4VAL, JX_T4DC, JX_T8X8, JX_T8DC, JX_C4DC, JX_C4, JX_RESIDUAL_KINDS };

typedef struct {
	uint32_t key, first, count, picture;  // first: in words
} JxDraw;

typedef struct {
	uint32_t luma[4][2], chroma[2][2];  // first and count of I4x4, I8x8, I16x16, PCM blocks; of chroma, PCM macroblocks
} JxLevel;

typedef struct {
	uint32_t key, source, target;
} JxLumaItem;

typedef struct {
	uint32_t key, words[7];
} JxChromaItem;

typedef struct {
	uint32_t stamp;
	uint16_t id, on;
} JxWeight;

typedef struct {
	uint32_t a, need, modes[2];
} JxIntra;

typedef struct {
	int width, height, count;  // in macroblocks
	uint32_t luma_pitch, chroma_pitch;  // of the frames, in words of four samples
	uint32_t zero;  // a cell of zeros

	// How many words t4b, luma and chroma have, which grow: jx_build sets them higher where it says JX_FULL. And how many
	// macroblocks with vectors below 8x8 luma_items and chroma_items have room for, by whether it's for a second reference.
	uint32_t t4b_room, luma_room, chroma_room, fine_room[2];

	// What the GPU reads: its memory, set by whoever opens this.
	uint32_t *t4a, *t4b, *t8, *c4;      // see h264_residual.py
	uint32_t *intra, *intra_chroma;     // see h264_intra.py
	uint32_t *luma, *chroma;            // see h264_motion.py
	uint16_t *weight_of;
	uint32_t *filter;                   // see h264_filter.py
	bool *quiet;                        // of a macroblock, the filter leaves its edges alone
	float *weights;

	uint32_t residual_first[JX_RESIDUAL_KINDS], residual_count[JX_RESIDUAL_KINDS];
	int intra_count, inter_count, levels;
	JxLevel level[JX_MAX_LEVELS];
	JxDraw luma_draws[JX_GROUPS][JX_MAX_DRAWS], chroma_draws[JX_GROUPS][JX_REFERENCES * JX_CHROMA_KEYS];
	int luma_draw_count[JX_GROUPS], chroma_draw_count[JX_GROUPS];
	bool two_lists;

	// The processor's own.
	int references, reference_of[JX_PICTURES];
	uint8_t pictures[JX_REFERENCES];
	uint32_t luma_counts[JX_GROUPS][JX_REFERENCES][JX_LUMA_KEYS], chroma_counts[JX_GROUPS][JX_REFERENCES][JX_CHROMA_KEYS];
	JxLumaItem *luma_items[JX_GROUPS];
	JxChromaItem *chroma_items[JX_GROUPS];
	uint32_t luma_item_count[JX_GROUPS], chroma_item_count[JX_GROUPS];
	JxIntra *intra_items;
	uint32_t *codes;
	uint32_t level_count[JX_MAX_LEVELS + 1][6], level_base[JX_MAX_LEVELS + 1][6];
	uint16_t *row_levels[2];
	JxWeight weight[33][33];
	uint32_t stamp, weight_count;
} JxLists;

static inline int jx_clip(int v, int a, int b)
{
	return v < a ? a : v > b ? b : v;
}

static inline int jx_chroma_qp(int q)
{
	static const uint8_t t[22] = { 29, 30, 31, 32, 32, 33, 34, 34, 35, 35, 36, 36, 37, 37, 37, 38, 38, 38, 39, 39, 39, 39 };
	q = jx_clip(q, 0, 51);
	return q < 30 ? q : t[q - 30];
}

// Dwords of the GPU's memory each list needs a macroblock at most, in the order jx_place hands it out.
enum {
	JX_T4A_WORDS = 32,
	JX_T4B_WORDS = 48,
	JX_T8_WORDS = 8,
	JX_C4_WORDS = 16,
	JX_INTRA_WORDS = 8,
	JX_INTRA_CHROMA_WORDS = 2,
	JX_LUMA_WORDS = 64 + 16,
	JX_CHROMA_WORDS = 96 + 24,
	JX_WEIGHT_OF_WORDS = 2,
	JX_FILTER_WORDS = 6,
	JX_FIXED_WORDS = JX_T4A_WORDS + JX_T8_WORDS + JX_C4_WORDS + JX_INTRA_WORDS + JX_INTRA_CHROMA_WORDS + JX_WEIGHT_OF_WORDS + JX_FILTER_WORDS,
	// What those that grow have at first. 19 films' pictures took up to 33, 16 and 24, and vectors below 8x8 were in up to 15% of
	// a picture's macroblocks, in none of most films. JX_SMALL_START: so little that they have to grow, for tests.
#ifndef JX_SMALL_START
	JX_T4B_START = 36,
	JX_LUMA_START = 20,
	JX_CHROMA_START = 28,
	JX_FINE_SHARE = 8,      // one in so many macroblocks
	JX_SLICES_START = 16,
#else
	JX_T4B_START = 3,
	JX_LUMA_START = 1,
	JX_CHROMA_START = 1,
	JX_FINE_SHARE = 1024,
	JX_SLICES_START = 1,
#endif
};

static inline size_t jx_list_bytes(const JxLists *o)
{
	return ((size_t)o->count * JX_FIXED_WORDS + o->t4b_room + o->luma_room + o->chroma_room) * 4 + JX_WEIGHTS * 48;
}

// Gives the lists their memory, jx_list_bytes of it. What they had is gone.
static inline void jx_place(JxLists *o, void *gpu_memory)
{
	const int n = o->count;
	uint32_t *p = gpu_memory;
	o->t4a = p;
	o->t4b = p += n * JX_T4A_WORDS;
	o->t8 = p += o->t4b_room;
	o->c4 = p += n * JX_T8_WORDS;
	o->intra = p += n * JX_C4_WORDS;
	o->intra_chroma = p += n * JX_INTRA_WORDS;
	o->luma = p += n * JX_INTRA_CHROMA_WORDS;
	o->chroma = p += o->luma_room;
	o->weight_of = (uint16_t *)(p += o->chroma_room);
	o->filter = p += n * JX_WEIGHT_OF_WORDS;
	o->weights = (float *)(p + n * JX_FILTER_WORDS);
	memcpy(o->weights, (const float[24]){ 1, 0, 0.5f, 0, 1, 0, 1, 0, 0.5f, 0.5f, 0, 0, 0.5f, 0.5f, 0.5f, 0, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0, 0 },
		96);
}

// Everything but the GPU's memory, which jx_place gives.
static inline bool jx_attach(JxLists *o, int width, int height, int luma_pitch, int chroma_pitch, uint32_t zero_cell)
{
	const int n = width * height;
	memset(o, 0, sizeof(*o));
	o->width = width;
	o->height = height;
	o->count = n;
	o->luma_pitch = luma_pitch / 4;
	o->chroma_pitch = chroma_pitch / 4;
	o->zero = zero_cell;
	o->t4b_room = n * JX_T4B_START;
	o->luma_room = n * JX_LUMA_START;
	o->chroma_room = n * JX_CHROMA_START;
	o->fine_room[0] = o->fine_room[1] = n / JX_FINE_SHARE + 1;
	bool good = (o->intra_items = malloc(n * sizeof(*o->intra_items))) && (o->codes = malloc(n * 5 * 4))
		&& (o->quiet = malloc(n * sizeof(bool)));
	for (int g = 0; g < JX_GROUPS; g++) {
		const int blocks = g / 2 ? 16 : 4, room = g / 2 ? (int)o->fine_room[g - 2] : n;
		good = good && (o->luma_items[g] = malloc(room * blocks * sizeof(JxLumaItem)))
			&& (o->chroma_items[g] = malloc(room * 4 * sizeof(JxChromaItem)));
	}
	for (int i = 0; i < 2; i++)
		good = good && (o->row_levels[i] = calloc(3 * width + 8, 2));
	return good;
}

static inline void jx_detach(JxLists *o)
{
	free(o->intra_items);
	free(o->codes);
	free(o->quiet);
	for (int g = 0; g < JX_GROUPS; g++) {
		free(o->luma_items[g]);
		free(o->chroma_items[g]);
	}
	free(o->row_levels[0]);
	free(o->row_levels[1]);
}

// A pair of reference indices' weights, -1 for a list not used: four floats of luma, eight of chroma (h264_motion.py).
static const JxWeight *jx_weight(JxLists *o, const H264Slice *s, int r0, int r1)
{
	JxWeight *const w = &o->weight[r0 + 1][r1 + 1];
	float f[12] = { 0 };
	if (w->stamp == o->stamp)
		return w;
	w->stamp = o->stamp;
	w->on = 0;
	if (r0 >= 0 && r1 >= 0) {
		int a[3], c[3], offset[3], shift[3];
		bool even = true;
		for (int k = 0; k < 3; k++) {
			if (s->weights == 2) {
				a[k] = s->implicit[r0][r1];
				c[k] = 64 - a[k];
				offset[k] = 0;
				shift[k] = 5;
			} else {
				const int16_t *const p0 = k ? s->chroma[0][r0][k - 1] : s->luma[0][r0];
				const int16_t *const p1 = k ? s->chroma[1][r1][k - 1] : s->luma[1][r1];
				a[k] = p0[0];
				c[k] = p1[0];
				offset[k] = (p0[1] + p1[1] + 1) >> 1;
				shift[k] = k ? s->chroma_shift : s->luma_shift;
			}
			even = even && a[k] == 1 << shift[k] && c[k] == 1 << shift[k] && !offset[k];
		}
		if (even)
			return w;
		f[0] = a[0] / (float)(2 << shift[0]);
		f[1] = c[0] / (float)(2 << shift[0]);
		f[2] = 0.5f + offset[0];
		f[4] = a[1] / (float)(2 << shift[1]);
		f[5] = c[1] / (float)(2 << shift[1]);
		f[6] = a[2] / (float)(2 << shift[2]);
		f[7] = c[2] / (float)(2 << shift[2]);
		f[8] = 0.5f + offset[1];
		f[9] = 0.5f + offset[2];
	} else {
		const int l = r0 < 0, r = l ? r1 : r0, d = 1 << s->luma_shift, e = 1 << s->chroma_shift;
		const int16_t *const y = s->luma[l][r], *const u = s->chroma[l][r][0], *const v = s->chroma[l][r][1];
		if (s->weights == 2 || (y[0] == d && !y[1] && u[0] == e && !u[1] && v[0] == e && !v[1]))
			return w;
		f[0] = y[0] / (float)d;
		f[2] = 0.5f + y[1];
		f[4] = u[0] / (float)e;
		f[6] = v[0] / (float)e;
		f[8] = 0.5f + u[1];
		f[9] = 0.5f + v[1];
	}
	w->on = 1;
	w->id = o->weight_count;
	if (o->weight_count < JX_WEIGHTS)
		memcpy(o->weights + 12 * o->weight_count, f, sizeof(f));
	o->weight_count++;
	return w;
}

// The entries of a macroblock's residual; returns its 8x8 blocks with some, luma in bits 0-3 and chroma in 4-7, or -1.
typedef struct {
	uint32_t *t4a, *one, *t4b, *t4dc, *t8, *t8dc, *c4dc, *c4;
} JxResidual;

static inline int jx_residual(JxResidual *to, const JxLists *o, const H264Mb *m, const H264Slice *s, uint32_t at)
{
	const uint32_t block = at * 4, coded = m->coded, zero = o->zero;
	const int inter = m->kind == JX_INTER, row = m->qp + (inter ? 52 : 0);
	uint32_t cell = m->cell;
	int some = 0;
	if (m->qp < 0 || m->qp > 51)
		return -1;
	if (m->flags & JX_T8x8) {
		for (uint32_t q = 0; q < 4; q++)
			if (coded >> 4 * q & 1) {
				to->t8[0] = cell;
				to->t8[1] = row | (block + q) << 16;
				to->t8 += 2;
				cell += 4;
				some |= 1 << q;
			}
	} else {
		const bool dc = m->flags & JX_LUMA_DC;
		const uint32_t dcs = cell;
		cell += dc;
		for (uint32_t q = 0; q < 4; q++) {
			const uint32_t own = coded >> 4 * q & 15;
			if (!own) {
				if (dc) {
					to->t8dc -= 2;
					to->t8dc[0] = dcs;
					to->t8dc[1] = block + q;
					some |= 1 << q;
				}
				continue;
			}
			some |= 1 << q;
			for (uint32_t k = 0; k < 4; k++) {
				const uint32_t value = dc ? dcs * 16 + q * 4 + k : zero * 16;
				const uint32_t where = (row * 4 + k) | (block + q) << 16;
				if (!(own >> k & 1)) {
					to->t4b[0] = value;
					to->t4b[1] = (block + q) * 4 + k;
					to->t4b += 2;
				} else if (dc) {
					to->t4dc -= 3;
					to->t4dc[0] = cell++;
					to->t4dc[1] = where;
					to->t4dc[2] = value;
				} else if (m->dconly >> (4 * q + k) & 1) {
					to->one -= 2;
					to->one[0] = cell++;
					to->one[1] = where;
				} else {
					to->t4a[0] = cell++;
					to->t4a[1] = where;
					to->t4a += 2;
				}
			}
		}
	}
	if (m->coded_c || m->flags & JX_CHROMA_DC) {
		const uint32_t add = inter ? 52 : 0;
		const uint32_t rows = (jx_chroma_qp(m->qp + s->chroma_qp_offset[0]) + add) << 16
			| (jx_chroma_qp(m->qp + s->chroma_qp_offset[1]) + add) << 24;
		const uint32_t dcs = m->flags & JX_CHROMA_DC ? cell++ : zero;
		uint32_t u = cell, v = cell + h264_bits(m->coded_c & 15);
		for (uint32_t q = 0; q < 4; q++) {
			const int own = m->coded_c >> q;
			if (own & 0x11) {
				to->c4 -= 4;
				to->c4[0] = own & 1 ? u++ : zero;
				to->c4[1] = own & 16 ? v++ : zero;
				to->c4[2] = dcs;
				to->c4[3] = rows | (block + q);
				some |= 16 << q;
			} else if (dcs != zero) {
				to->c4dc[0] = dcs;
				to->c4dc[1] = block + q;
				to->c4dc += 2;
				some |= 16 << q;
			}
		}
	}
	return some;
}

// Where a position ends up that points too far out of the picture: at samples that are all the same as there, and at the
// same place in its word.
static inline int jx_within(int at, int size, int before, int after)
{
	return at < -before ? -before + (at & 3) : at > size + after ? size + after + (at & 3) : at;
}

static inline int jx_reference(JxLists *o, int picture)
{
	int slot = o->reference_of[picture];
	if (slot < 0) {
		slot = o->reference_of[picture] = o->references++;
		o->pictures[slot] = picture;
		for (int g = 0; g < JX_GROUPS; g++) {
			memset(o->luma_counts[g][slot], 0, sizeof(o->luma_counts[g][slot]));
			memset(o->chroma_counts[g][slot], 0, sizeof(o->chroma_counts[g][slot]));
		}
	}
	return slot;
}

static inline int jx_what(bool fine, bool second, bool last, bool weighted, bool some)
{
	if (second)
		return weighted || fine ? JX_WEIGHTED_AVERAGE : JX_AVERAGE;
	return !last ? JX_PLAIN : weighted || (fine && some) ? JX_WEIGHTED : some ? JX_RESIDUAL : JX_PLAIN;
}

// The luma block at (x, y), its first element target, predicted from one reference.
static inline void jx_predict_luma(JxLists *o, int group, int slot, int x, int y, uint32_t target, const int16_t mv[2], int what)
{
	const int sx = jx_within(x + (mv[0] >> 2), o->width * 16, 16, 4) - 2, sy = jx_clip(y + (mv[1] >> 2), -16, o->height * 16 + 4) - 2;
	const uint32_t key = what << 6 | (mv[1] & 3) << 4 | (mv[0] & 3) << 2 | (sx & 3);
	JxLumaItem *const item = &o->luma_items[group][o->luma_item_count[group]++];
	item->key = slot << 16 | key;
	item->source = (sy + JX_LUMA_PAD) * o->luma_pitch + ((sx + JX_LUMA_PAD) >> 2);
	item->target = target;
	o->luma_counts[group][slot][key]++;
}

// Where a chroma block at (x, y) starts in a plane, in samples.
static inline uint32_t jx_chroma_source(const JxLists *o, int x, int y, const int16_t mv[2])
{
	const int sx = jx_within(x + (mv[0] >> 3), o->width * 8, 8, 0), sy = jx_clip(y + (mv[1] >> 3), -8, o->height * 8);
	return (sy + JX_CHROMA_PAD) * o->chroma_pitch * 4 + sx + JX_CHROMA_PAD;
}

// Room for one more macroblock with vectors below 8x8.
static bool jx_fine_room(JxLists *o)
{
	for (int l = 0; l < 2; l++) {
		const uint32_t room = 2 * o->fine_room[l];
		if (o->luma_item_count[2 + l] + 16 <= o->fine_room[l] * 16 && o->chroma_item_count[2 + l] + 4 <= o->fine_room[l] * 4)
			continue;
		JxLumaItem *const luma = realloc(o->luma_items[2 + l], room * 16 * sizeof(*luma));
		if (!luma)
			return false;
		o->luma_items[2 + l] = luma;
		JxChromaItem *const chroma = realloc(o->chroma_items[2 + l], room * 4 * sizeof(*chroma));
		if (!chroma)
			return false;
		o->chroma_items[2 + l] = chroma;
		o->fine_room[l] = room;
	}
	return true;
}

static inline int jx_inter(JxLists *o, const H264Head *head, const H264Slice *s, const H264Mb *m, const H264Fine *fines, int at, int some)
{
	const int x = at % o->width * 16, y = at / o->width * 16;
	const bool fine = m->flags & JX_FINE;
	if (fine && m->fine >= head->fines)
		return 3;
	if (fine && !jx_fine_room(o))
		return JX_NO_MEMORY;
	for (int q = 0; q < 4; q++) {
		const int r[2] = { m->u.ref[0][q], m->u.ref[1][q] }, bx = x + q % 2 * 8, by = y + q / 2 * 8;
		const uint32_t block = at * 4 + q;
		const int own = (some >> q & 1) | (some >> (4 + q) & 1) << 4;
		bool weighted = false;
		if (r[0] >= s->refs[0] || r[1] >= s->refs[1] || r[0] < -1 || r[1] < -1 || (r[0] & r[1]) < 0)
			return 3;
		if (s->weights) {
			const JxWeight *const w = jx_weight(o, s, r[0], r[1]);
			if (o->weight_count > JX_WEIGHTS)
				return 2;
			weighted = w->on;
			o->weight_of[block] = w->id;
		}
		if (!weighted)
			o->weight_of[block] = (r[0] | r[1]) >= 0 ? JX_MEAN : JX_SAME;
		for (int l = 0; l < 2; l++) {
			if (r[l] < 0)
				continue;
			const int second = l && r[0] >= 0, last = l || r[1] < 0;
			if (s->ref[l][r[l]] >= JX_PICTURES || (o->reference_of[s->ref[l][r[l]]] < 0 && o->references == JX_REFERENCES))
				return 3;
			const int slot = jx_reference(o, s->ref[l][r[l]]);
			const int group = fine * 2 + second, what = jx_what(fine, second, last, weighted, last && own & 1);
			const int what_chroma = jx_what(fine, second, last, weighted, last && own >> 4);
			const uint32_t target = (block * 16) | (last && own & 1 ? JX_SOME : 0);
			JxChromaItem *const c = &o->chroma_items[group][o->chroma_item_count[group]++];
			c->words[1] = block * 8 | (last && own >> 4 ? JX_SOME : 0);
			if (!fine) {
				const int16_t *const mv = m->mv[l][q];
				const uint32_t source = jx_chroma_source(o, bx / 2, by / 2, mv);
				jx_predict_luma(o, group, slot, bx, by, target, mv, what);
				c->key = slot << 16 | what_chroma << 2 | (source & 3);
				c->words[0] = source >> 2;
				c->words[2] = (uint32_t)(mv[0] & 7) << 16 | (mv[1] & 7);
			} else {
				c->key = slot << 16 | what_chroma << 2;
				c->words[0] = c->words[2] = 0;
				for (int k = 0; k < 4; k++) {
					const int16_t *const mv = fines[m->fine].mv[l][(q / 2 * 2 + k / 2) * 4 + q % 2 * 2 + k % 2];
					jx_predict_luma(o, group, slot, bx + k % 2 * 4, by + k / 2 * 4, target + k % 2 * 8 + k / 2 * 4, mv, what);
					c->words[3 + k] = jx_chroma_source(o, bx / 2 + k % 2 * 2, by / 2 + k / 2 * 2, mv);
					c->words[0] |= (uint32_t)(mv[0] & 7) << 8 * (3 - k);
					c->words[2] |= (uint32_t)(mv[1] & 7) << 8 * (3 - k);
				}
			}
			o->chroma_counts[group][slot][c->key & 0xFFFF]++;
		}
	}
	return 0;
}

// Which neighbours a mode reads: left 1, up 2, up right 4, up left 8.
static const uint8_t jx_need8[9] = { 14, 9, 15, 14, 15, 15, 15, 14, 9 };

static inline bool jx_left(int m)
{
	return m != 0 && m != 3 && m != 7;
}

static inline bool jx_up(int m)
{
	return m != 1 && m != 8;
}

static inline bool jx_corner(int m)
{
	return m >= 4 && m <= 6;
}

// Four Intra4x4 blocks as one 8x8 block: what they need from around it.
static inline int jx_need4(int a, int b, int c)
{
	return (jx_left(a) || jx_left(c) || jx_corner(c)) | (jx_up(a) || jx_up(b) || jx_corner(b)) << 1 | (b == 3 || b == 7) << 2 | jx_corner(a) << 3;
}

// The neighbours of a macroblock's 8x8 blocks that exist, from the macroblock's own.
static inline int jx_around(int own, int q)
{
	switch (q) {
	case 0: return (own & 1) | (own >> 1 & 1) * 6 | (own & 8);
	case 1: return 1 | (own & 2) | (own & 4) | (own & 2) << 2;
	case 2: return (own & 1) | 6 | (own & 1) << 3;
	default: return 11;
	}
}

static int jx_intra(JxIntra *r, const JxLists *o, const H264Head *head, const H264Mb *m, int at, int some)
{
	const H264Mb *const up = m - o->width;
	const int x = at % o->width, y = at / o->width, kind = m->kind, mode = m->modes & 3, chroma = m->modes >> 2 & 3;
	const uint8_t *const p = m->u.pred;
	const H264Mb *const around[4] = { x ? m - 1 : NULL, y ? up : NULL, y && x + 1 < o->width ? up + 1 : NULL, y && x ? up - 1 : NULL };
	int has = 0, inter = 0;
	uint32_t need = 0;
	for (int i = 0; i < 4; i++)
		if (around[i] && around[i]->slice == m->slice && (around[i]->kind || !head->constrained_intra)) {
			has |= 1 << i;
			inter |= !around[i]->kind << i;
		}
	const int use = has & ~inter;  // inter macroblocks are there before the first level
	r->a = (uint32_t)at << 16 | some << 8 | (m->modes & 15) << 4 | kind;
	r->modes[0] = m->cell;
	if (kind == JX_I16x16) {
		need = (mode ? use & 1 : 0) | (mode != 1 ? use & 2 : 0) | (mode == 3 ? use & 8 : 0);
	} else if (kind == JX_I8x8) {
		for (int q = 0; q < 4; q++) {
			if (p[q] > 8)
				return 3;
			need |= (jx_need8[p[q]] & jx_around(use, q)) << 4 * q;
		}
		memcpy(r->modes, p, 8);
	} else if (kind == JX_I4x4) {
		for (int q = 0; q < 4; q++) {
			const int a = p[2 * q] & 15, b = p[2 * q] >> 4, c = p[2 * q + 1] & 15, d = p[2 * q + 1] >> 4;
			if (a > 8 || b > 8 || c > 8 || d > 8)
				return 3;
			need |= (jx_need4(a, b, c) & jx_around(use, q)) << 4 * q;
		}
		memcpy(r->modes, p, 8);
	}
	if (kind != JX_PCM)
		need |= ((chroma != 2 ? use & 1 : 0) | (chroma != 1 ? use & 2 : 0) | (chroma == 3 ? use & 8 : 0)) << 16;
	r->need = need | (uint32_t)has << 20;
	return 0;
}

// Every intra block's level, one more than the highest it reads from, and its place in it.
static int jx_levels(JxLists *o)
{
	const int width = o->width;
	int highest = 0, row = -1, left[2] = { 0, 0 }, left_chroma = 0;
	uint32_t *code = o->codes;
	memset(o->level_count[0], 0, sizeof(o->level_count[0]));
	// A row of macroblocks' lowest 8x8 blocks, then of its chroma, each with one more on both sides.
	uint16_t *now = NULL, *up = NULL;
	for (int i = 0; i < o->intra_count; i++, code += 5) {
		const JxIntra *const r = &o->intra_items[i];
		const int at = r->a >> 16, x = at % width, kind = r->a & 7;
		int level[5];
		if (at / width != row) {
			row = at / width;
			now = o->row_levels[row & 1] + 2;
			up = o->row_levels[~row & 1] + 2;
		}
		const int above[5] = { up[2 * x - 1], up[2 * x], up[2 * x + 1], up[2 * x + 2], 0 };
		uint16_t *const now_chroma = now + 2 * width + 4, *const up_chroma = up + 2 * width + 4;
#define JX_MOST(bit, value) if (r->need >> (bit) & 1 && (value) > most) most = (value)
		int most = 0;
		JX_MOST(16, left_chroma);
		JX_MOST(17, up_chroma[x]);
		JX_MOST(19, up_chroma[x - 1]);
		level[4] = kind == JX_PCM ? 1 : most + 1;
		if (kind == JX_I4x4 || kind == JX_I8x8) {
			for (int q = 0; q < 4; q++) {
				const int from[4][4] = { { left[0], above[1], above[2], above[0] }, { level[0], above[2], above[3], above[1] },
					{ left[1], level[0], level[1], left[0] }, { level[2], level[1], 0, level[0] } };
				most = 0;
				for (int k = 0; k < 4; k++)
					JX_MOST(4 * q + k, from[q][k]);
				level[q] = most + 1;
			}
		} else {
			most = 0;
			JX_MOST(0, left[0]);
			JX_MOST(0, left[1]);
			JX_MOST(1, above[1]);
			JX_MOST(1, above[2]);
			JX_MOST(3, above[0]);
			level[0] = level[1] = level[2] = level[3] = most + 1;
		}
#undef JX_MOST
		for (int k = 0; k < 5; k++) {
			while (level[k] > highest) {
				if (++highest > JX_MAX_LEVELS)
					return 3;
				memset(o->level_count[highest], 0, sizeof(o->level_count[highest]));
			}
			const int own = k == 4 ? 4 + (kind == JX_PCM) : kind - 1;
			code[k] = level[k] << 19 | own << 16;
			code[k] |= o->level_count[level[k]][own]++;
		}
		now[2 * x] = left[0] = level[2];
		now[2 * x + 1] = level[3];
		left[0] = level[1];
		left[1] = level[3];
		now_chroma[x] = left_chroma = level[4];
	}
	uint32_t luma = 0, chroma = 0;
	for (int l = 1; l <= highest; l++) {
		for (int k = 0; k < 4; k++) {
			o->level_base[l][k] = o->level[l - 1].luma[k][0] = luma;
			luma += o->level[l - 1].luma[k][1] = o->level_count[l][k];
		}
		for (int k = 0; k < 2; k++) {
			o->level_base[l][4 + k] = o->level[l - 1].chroma[k][0] = chroma;
			chroma += o->level[l - 1].chroma[k][1] = o->level_count[l][4 + k];
		}
	}
	o->levels = highest;
	code = o->codes;
	for (int i = 0; i < o->intra_count; i++, code += 5) {
		const JxIntra *const r = &o->intra_items[i];
		const uint32_t at = r->a >> 16, kind = r->a & 7, some = r->a >> 8 & 255, has = r->need >> 20 & 15;
		for (uint32_t q = 0; q < 5; q++) {
			const uint32_t place = o->level_base[code[q] >> 19][code[q] >> 16 & 7] + (code[q] & 0xFFFF);
			uint32_t *const to = q == 4 ? o->intra_chroma + 2 * place : o->intra + 2 * place;
			if (q == 4) {
				to[0] = at | has << 16 | (some >> 4) << 24;
				to[1] = kind == JX_PCM ? r->modes[0] : r->a >> 6 & 3;
				continue;
			}
			const uint32_t around = kind == JX_I16x16 ? has : (uint32_t)jx_around(has, q);
			to[0] = (at * 4 + q) | around << 16 | (some >> q & 1) << 24;
			if (kind == JX_PCM)
				to[1] = r->modes[0];
			else if (kind == JX_I16x16)
				to[1] = r->a >> 4 & 3;
			else {
				const uint8_t *const p = (const uint8_t *)r->modes;
				to[1] = kind == JX_I8x8 ? p[q] : (p[2 * q] & 15) | (p[2 * q] >> 4) << 8 | (p[2 * q + 1] & 15) << 16 | (uint32_t)(p[2 * q + 1] >> 4) << 24;
			}
		}
	}
	return 0;
}

// Partitions into the lists, together those one draw takes.
static int jx_sort(JxLists *o)
{
	uint32_t luma = 0, chroma = 0;
	for (int g = 0; g < JX_GROUPS; g++) {
		const int words = g / 2 ? 7 : 3;
		o->luma_draw_count[g] = o->chroma_draw_count[g] = 0;
		for (int slot = 0; slot < o->references; slot++) {
			if (o->luma_item_count[g])
				for (int key = 0; key < JX_LUMA_KEYS; key++) {
					uint32_t *const count = &o->luma_counts[g][slot][key];
					if (!*count)
						continue;
					if (o->luma_draw_count[g] == JX_MAX_DRAWS)
						return 3;
					o->luma_draws[g][o->luma_draw_count[g]++] = (JxDraw){ key, luma, *count, o->pictures[slot] };
					const uint32_t first = luma;
					luma += 2 * *count;
					*count = first;
				}
			for (int key = 0; key < JX_CHROMA_KEYS; key++) {
				uint32_t *const count = &o->chroma_counts[g][slot][key];
				if (!*count)
					continue;
				o->chroma_draws[g][o->chroma_draw_count[g]++] = (JxDraw){ key, chroma, *count, o->pictures[slot] };
				const uint32_t first = chroma;
				chroma += words * *count;
				*count = first;
			}
		}
		for (uint32_t i = 0; i < o->luma_item_count[g]; i++) {
			const JxLumaItem *const item = &o->luma_items[g][i];
			uint32_t *const place = &o->luma_counts[g][item->key >> 16][item->key & 0xFFFF], *const to = o->luma + *place;
			*place += 2;
			to[0] = item->source;
			to[1] = item->target;
		}
		for (uint32_t i = 0; i < o->chroma_item_count[g]; i++) {
			const JxChromaItem *const item = &o->chroma_items[g][i];
			uint32_t *const place = &o->chroma_counts[g][item->key >> 16][item->key & 0xFFFF], *const to = o->chroma + *place;
			*place += words;
			for (int w = 0; w < words; w++)
				to[w] = item->words[w];
		}
	}
	return 0;
}

// What the filter's strengths are made from: a macroblock's edges, 0 for none, 1 by what they part, 3 and 4 of intra
// macroblocks; its pictures, where its vectors lie behind all macroblocks' records, its levels and QPs.
static inline bool jx_near(const int16_t a[2], const int16_t b[2])
{
	return (unsigned)(a[0] - b[0] + 3) < 7 && (unsigned)(a[1] - b[1] + 3) < 7;
}

// Whether the edge between m, all of it with the same references, and a neighbour has strength 0. May say no where it has.
// The neighbour's 8x8 blocks a and b lie at m's a ^ across and b ^ across.
static inline bool jx_alike(const H264Mb *m, const H264Mb *other, int coded, int a, int b, int across)
{
	if (other->slice != m->slice || other->kind || other->flags & JX_FINE || other->coded & coded)
		return false;
	for (int l = 0; l < 2; l++)
		if (other->u.ref[l][a] != m->u.ref[l][0] || other->u.ref[l][b] != m->u.ref[l][0] || !jx_near(other->mv[l][a], m->mv[l][a ^ across])
			|| !jx_near(other->mv[l][b], m->mv[l][b ^ across]))
			return false;
	return true;
}

// Whether the filter leaves all edges of a macroblock as they are, by the modes jx_filter makes.
static inline bool jx_quiet(const JxLists *o, const H264Mb *m, uint32_t modes)
{
	if (!modes)
		return true;
	if (m->kind || m->flags & JX_FINE || m->coded)
		return false;
	for (int l = 0; l < 2; l++)
		for (int q = 1; q < 4; q++)
			if (m->u.ref[l][q] != m->u.ref[l][0] || !jx_near(m->mv[l][q], m->mv[l][q ^ 1])
				|| !jx_near(m->mv[l][q], m->mv[l][q ^ 2]))
				return false;
	// The neighbours' blocks along the edge, in decoding order: 5, 7, 13 and 15; 10, 11, 14 and 15.
	return (!(modes & 255) || jx_alike(m, m - 1, 0xA0A0, 1, 3, 1)) && (!(modes >> 8 & 255) || jx_alike(m, m - o->width, 0xCC00, 2, 3, 2));
}

static inline void jx_filter(JxLists *o, const H264Slice *s, const H264Mb *m, int at)
{
	uint32_t *const to = o->filter + JX_FILTER_WORDS * at;
	const int x = at % o->width, intra = m->kind != JX_INTER;
	uint32_t modes = 0;
	if (s->filter != 1) {
		const H264Mb *const left = x ? m - 1 : NULL, *const up = at >= o->width ? m - o->width : NULL;
		if (left && (s->filter == 0 || left->slice == m->slice))
			modes = intra || left->kind ? 4 : 1;
		if (up && (s->filter == 0 || up->slice == m->slice))
			modes |= (intra || up->kind ? 4 : 1) << 8;
		modes |= (intra ? 3 : 1) << 16 | (uint32_t)(m->flags & JX_T8x8 ? 1 : 0) << 24;
	}
	to[0] = modes;
	o->quiet[at] = jx_quiet(o, m, modes);
	to[1] = to[2] = ~0u;
	if (!intra)
		for (int l = 0; l < 2; l++) {
			uint32_t pictures = 0;
			for (int q = 0; q < 4; q++)
				pictures |= (uint32_t)(m->u.ref[l][q] < 0 ? 255 : s->ref[l][m->u.ref[l][q]]) << 8 * q;
			to[1 + l] = pictures;
		}
	to[3] = !intra && m->flags & JX_FINE ? (o->count * 16 + m->fine * 32) | 1 << 20 : (uint32_t)at * 16 + 8;
	to[4] = m->coded | (uint32_t)(s->beta + 12) << 16;
	to[5] = m->qp | jx_chroma_qp(m->qp + s->chroma_qp_offset[0]) << 8 | jx_chroma_qp(m->qp + s->chroma_qp_offset[1]) << 16
		| (uint32_t)(s->alpha + 12) << 24;
}

static inline uint32_t jx_at_most(uint32_t a, uint32_t b)
{
	return a < b ? a : b;
}

// Whether the vectors' lists have the room; if not, sets how much they need.
static bool jx_motion_room(JxLists *o)
{
	uint32_t luma = 0, chroma = 0;
	for (int g = 0; g < JX_GROUPS; g++) {
		luma += 2 * o->luma_item_count[g];
		chroma += (g / 2 ? 7 : 3) * o->chroma_item_count[g];
	}
	if (luma <= o->luma_room && chroma <= o->chroma_room)
		return true;
	if (luma > o->luma_room)
		o->luma_room = jx_at_most(luma + luma / 8, o->count * JX_LUMA_WORDS);
	if (chroma > o->chroma_room)
		o->chroma_room = jx_at_most(chroma + chroma / 8, o->count * JX_CHROMA_WORDS);
	return false;
}

// 0, or why not.
static inline int jx_build(JxLists *o, const H264Head *head, const H264Slice *slices, const H264Mb *mbs, const H264Fine *fines)
{
	const int n = o->count;
	JxResidual to = { o->t4a, o->t4a + 32 * n, o->t4b, o->t4b + o->t4b_room, o->t8, o->t8 + 8 * n, o->c4, o->c4 + 16 * n };
	const H264Slice *s = NULL;
	int slice = -1;
	o->intra_count = o->inter_count = o->levels = o->references = 0;
	o->weight_count = JX_MEAN + 1;
	o->two_lists = false;
	memset(o->reference_of, -1, sizeof(o->reference_of));
	memset(o->luma_item_count, 0, sizeof(o->luma_item_count));
	memset(o->chroma_item_count, 0, sizeof(o->chroma_item_count));
	for (int at = 0; at < n; at++) {
		const H264Mb *const m = &mbs[at];
		int some = 0, error;
		if (at % o->width == 0 && o->t4b_room < JX_T4B_WORDS * (uint32_t)n && to.t4dc - to.t4b < JX_T4B_WORDS * o->width) {
			// Whole macroblocks' worth, as the entries from the end have three words.
			o->t4b_room = jx_at_most((o->t4b_room / 2 * 3 / 48 + o->width + 1) * 48, JX_T4B_WORDS * n);
			return JX_FULL;
		}
		if (m->slice != slice) {
			slice = m->slice;
			if (slice >= head->slices)
				return 3;
			s = &slices[slice];
			o->two_lists |= s->refs[1] != 0;
			if (++o->stamp == 0) {
				memset(o->weight, 0, sizeof(o->weight));
				o->stamp = 1;
			}
		}
		if (m->kind != JX_PCM && (m->coded | m->coded_c | (m->flags & (JX_LUMA_DC | JX_CHROMA_DC))))
			some = jx_residual(&to, o, m, s, at);
		if (some < 0 || m->kind > JX_PCM)
			return 3;
		if (m->kind) {
			error = jx_intra(&o->intra_items[o->intra_count++], o, head, m, at, some);
		} else {
			o->inter_count++;
			error = jx_inter(o, head, s, m, fines, at, some);
		}
		if (error)
			return error;
		jx_filter(o, s, m, at);
	}
	const uint32_t first[JX_RESIDUAL_KINDS] = { [JX_T4ONE] = (to.one - o->t4a) / 2, [JX_T4DC] = (to.t4dc - o->t4b) / 3,
		[JX_T8DC] = (to.t8dc - o->t8) / 2, [JX_C4] = (to.c4 - o->c4) / 4 };
	const uint32_t end[JX_RESIDUAL_KINDS] = { (to.t4a - o->t4a) / 2, 16 * n, (to.t4b - o->t4b) / 2, o->t4b_room / 3, (to.t8 - o->t8) / 2, 4 * n,
		(to.c4dc - o->c4) / 2, 4 * n };
	for (int k = 0; k < JX_RESIDUAL_KINDS; k++) {
		o->residual_first[k] = first[k];
		o->residual_count[k] = end[k] - first[k];
	}
	if (!jx_motion_room(o))
		return JX_FULL;
	const int error = jx_levels(o);
	return error ? error : jx_sort(o);
}

// The filter's tables: by index A alpha, then tc0 + 1 for strengths 1 to 3; by index B beta.
static inline void jx_filter_tables(float *t)
{
	static const uint8_t alpha[52] = { [16] = 4, 4, 5, 6, 7, 8, 9, 10, 12, 13, 15, 17, 20, 22, 25, 28, 32, 36, 40, 45, 50, 56, 63, 71,
		80, 90, 101, 113, 127, 144, 162, 182, 203, 226, 255, 255 };
	static const uint8_t beta[52] = { [16] = 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14,
		14, 15, 15, 16, 16, 17, 17, 18, 18 };
	static const uint8_t tc0[3][52] = {
		{ [23] = 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 4, 4, 4, 5, 6, 6, 7, 8, 9, 10, 11, 13 },
		{ [21] = 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 4, 4, 5, 5, 6, 7, 8, 8, 10, 11, 12, 13, 15, 17 },
		{ [17] = 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 4, 4, 4, 5, 6, 6, 7, 8, 9, 10, 11, 13, 14, 16, 18, 20, 23, 25 },
	};
	for (int i = 0; i < 52; i++, t += 8) {
		t[0] = alpha[i];
		for (int k = 0; k < 3; k++)
			t[1 + k] = tc0[k][i] + 1;
		t[4] = beta[i];
		t[5] = t[6] = t[7] = 0;
	}
}

// Scale tables: rows of 16 floats for luma's QPs in intra and inter macroblocks, Cb's and Cr's; then 8x8 blocks' of flat
// lists, 8 floats a row, and of any lists, 64.
enum { JX_SCALE8 = 6 * 52 * 16, JX_SCALE8W = JX_SCALE8 + 104 * 8, JX_SCALE_FLOATS = JX_SCALE8W + 104 * 64 };

static inline void jx_scale(const H264Head *p, float *t)
{
	static const uint8_t v4[6][3] = { { 10, 13, 16 }, { 11, 14, 18 }, { 13, 16, 20 }, { 14, 18, 23 }, { 16, 20, 25 }, { 18, 23, 29 } };
	static const uint8_t v8[6][6] = { { 20, 18, 32, 19, 25, 24 }, { 22, 19, 35, 21, 28, 26 }, { 26, 23, 42, 24, 33, 31 },
		{ 28, 25, 45, 26, 35, 33 }, { 32, 28, 51, 30, 40, 38 }, { 36, 32, 58, 34, 46, 43 } };
	static const uint8_t order[6] = { 0, 3, 1, 4, 2, 5 }, flat[8] = { 0, 3, 4, 0, 1, 5, 2, 0 };
	for (int i = 0; i < 6; i++)
		for (int q = 0; q < 52; q++)
			for (int c = 0; c < 4; c++)
				for (int r = 0; r < 4; r++)
					t[(i * 52 + q) * 16 + c * 4 + r] = (float)((p->scaling ? p->scale4[order[i]][r * 4 + c] : 16)
						* v4[q % 6][r & c & 1 ? 2 : (r | c) & 1] << q / 6) / 16;
	for (int i = 0; i < 2; i++)
		for (int q = 0; q < 52; q++) {
			for (int c = 0; c < 8; c++)
				t[JX_SCALE8 + (i * 52 + q) * 8 + c] = (float)(16 * v8[q % 6][flat[c]] << q / 6) / 64;
			for (int c = 0; c < 8; c++)
				for (int r = 0; r < 8; r++) {
					const int a = r & 3, b = c & 3;
					const int kind = !a && !b ? 0 : a & b & 1 ? 1 : a == 2 && b == 2 ? 2 : (!a && b & 1) || (a & 1 && !b) ? 3
						: (!a && b == 2) || (a == 2 && !b) ? 4 : 5;
					t[JX_SCALE8W + (i * 52 + q) * 64 + c * 8 + r] = (float)((p->scaling ? p->scale8[i][r * 8 + c] : 16)
						* v8[q % 6][kind] << q / 6) / 64;
				}
		}
}
#endif
