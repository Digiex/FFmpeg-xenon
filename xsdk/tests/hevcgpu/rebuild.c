#include "rebuild.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

static int clamp(int v, int low, int high)
{
	return v < low ? low : v > high ? high : v;
}

int hevc_planes_open(HevcPlanes *p, int width, int height)
{
	p->width = width;
	p->height = height;
	for (int c = 0; c < 3; c++)
		p->plane[c] = malloc(sizeof(uint16_t) * (width >> !!c) * (height >> !!c));
	return p->plane[0] && p->plane[1] && p->plane[2] ? 0 : -1;
}

void hevc_planes_close(HevcPlanes *p)
{
	for (int c = 0; c < 3; c++)
		free(p->plane[c]);
	memset(p, 0, sizeof(*p));
}

// --- motion compensation, 8.5.3.3.3

static const int8_t LUMA[4][8] = { { 0, 0, 0, 64 }, { -1, 4, -10, 58, 17, -5, 1, 0 }, { -1, 4, -11, 40, 40, -11, 4, -1 }, { 0, 1, -5, 17, 58, -10, 4, -1 } };
static const int8_t CHROMA[8][4] = { { 0, 64, 0, 0 }, { -2, 58, 10, -2 }, { -4, 54, 16, -2 }, { -6, 46, 28, -4 }, { -4, 36, 36, -4 }, { -4, 28, 46, -6 },
	{ -2, 16, 54, -4 }, { -2, 10, 58, -2 } };

// A sample of 14 bits' worth, x and y in fractions of a sample.
static int fetch(const HevcPlanes *p, int c, int bits, int x, int y)
{
	const int log2 = c ? 3 : 2, taps = c ? 4 : 8, before = c ? 1 : 3, width = p->width >> !!c, height = p->height >> !!c;
	const int fx = x & ((1 << log2) - 1), fy = y & ((1 << log2) - 1);
	const int8_t *const h = c ? CHROMA[fx] : LUMA[fx], *const v = c ? CHROMA[fy] : LUMA[fy];
	int sum = 0;
	x >>= log2;
	y >>= log2;
	if (!fx && !fy)
		return p->plane[c][clamp(y, 0, height - 1) * width + clamp(x, 0, width - 1)] << (14 - bits);
	for (int j = 0; j < taps; j++) {
		if (!v[j] || (!fy && j != before))
			continue;
		const uint16_t *const row = p->plane[c] + clamp(y + j - before, 0, height - 1) * width;
		int across = 0;
		if (fx) {
			for (int i = 0; i < taps; i++)
				across += h[i] * row[clamp(x + i - before, 0, width - 1)];
			across >>= bits - 8;
		} else
			across = row[clamp(x, 0, width - 1)];
		sum = fy ? sum + v[j] * across : across;
	}
	return fy ? sum >> (fx ? 6 : bits - 8) : sum;
}

static int predict(const HevcPicture *in, HevcPlanes *out, const HevcPlanes *const *references)
{
	const int bits = in->head->bits, most = (1 << bits) - 1;
	for (int n = 0; n < in->unit_count; n++) {
		const HevcUnit *const u = &in->units[n];
		const HevcSlice *const s = &in->slices[u->slice];
		const bool weighted = in->head->flags & (s->type ? HEVC_HEAD_WEIGHTS_P : HEVC_HEAD_WEIGHTS_B);
		const bool two = u->ref[0] != HEVC_NO_PICTURE && u->ref[1] != HEVC_NO_PICTURE;
		for (int list = 0; list < 2; list++)
			if (u->ref[list] != HEVC_NO_PICTURE && (!references[u->ref[list]] || !references[u->ref[list]]->plane[0]))
				return -1;
		for (int c = 0; c < 3; c++) {
			const int half = !!c, x0 = (u->where & 1023) * 4 >> half, y0 = (u->where >> 10 & 1023) * 4 >> half;
			const int width = ((u->where >> 20 & 15) + 1) * 4 >> half, height = ((u->where >> 24 & 15) + 1) * 4 >> half;
			const int one = 4 << half, shift = 14 - bits;       // vectors are in 1/4 of a luma sample, 1/8 of a chroma one
			for (int y = y0; y < y0 + height; y++)
				for (int x = x0; x < x0 + width; x++) {
					int value[2] = { 0 }, weight[2] = { 0 }, offset[2] = { 0 }, result;
					for (int list = 0; list < 2; list++)
						if (u->ref[list] != HEVC_NO_PICTURE) {
							const int i = u->index >> 4 * list & 15;
							value[list] = fetch(references[u->ref[list]], c, bits, x * one + u->mv[list][0], y * one + u->mv[list][1]);
							weight[list] = c ? s->chroma[list][i][c - 1][0] : s->luma[list][i][0];
							offset[list] = (c ? s->chroma[list][i][c - 1][1] : s->luma[list][i][1]) * (1 << (bits - 8));
						}
					const int down = (c ? s->chroma_shift : s->luma_shift) + shift;
					if (two && weighted)
						result = (value[0] * weight[0] + value[1] * weight[1] + (offset[0] + offset[1] + 1) * (1 << down)) >> (down + 1);
					else if (two)
						result = (value[0] + value[1] + (1 << shift)) >> (shift + 1);
					else {
						const int list = u->ref[0] == HEVC_NO_PICTURE;
						if (weighted)
							result = ((value[list] * weight[list] + (1 << (down - 1))) >> down) + offset[list];
						else
							result = (value[list] + (1 << (shift - 1))) >> shift;
					}
					out->plane[c][y * (out->width >> half) + x] = clamp(result, 0, most);
				}
		}
	}
	return 0;
}

// --- residual, 8.6.4

// cos(k * pi / 64), as the standard has them
static const int8_t COSINES[33] = { 64, 90, 90, 90, 89, 88, 87, 85, 83, 82, 80, 78, 75, 73, 70, 67, 64, 61, 57, 54, 50, 46, 43, 38, 36, 31, 25, 22, 18, 13, 9, 4, 0 };
static const int8_t SINES[4][4] = { { 29, 55, 74, 84 }, { 74, 74, 0, -74 }, { 84, -29, -74, 55 }, { 55, -84, 74, -29 } };

static int basis(int kind, int size, int k, int i)
{
	if (kind == HEVC_DST)
		return SINES[k][i];
	int m = k * (32 / size) * (2 * i + 1) % 128;
	if (m > 64)
		m = 128 - m;
	return m > 32 ? -COSINES[64 - m] : COSINES[m];
}

static void residual(const HevcPicture *in, const HevcTransform *t, int16_t *plane, int stride)
{
	const int size = 1 << HEVC_WHERE_LOG2(t->where), kind = t->where >> 24 & 3, shift = 20 - in->head->bits;
	static _Thread_local int coeffs[32][32], middle[32][32];
	const HevcCell *cell = in->cells + t->cell;
	memset(coeffs, 0, sizeof(coeffs));
	if (t->where & HEVC_DC_ONLY)
		coeffs[0][0] = (int32_t)t->cell;
	else
		for (int column = 0; column < size / 4; column++)
			for (uint32_t row = 0; row < (t->rows >> 4 * column & 15); row++, cell++)
				for (int i = 0; i < 16; i++)
					coeffs[row * 4 + i / 4][column * 4 + i % 4] = cell->v[i];
	plane += HEVC_WHERE_Y(t->where) * stride + HEVC_WHERE_X(t->where);
	if (kind == HEVC_SKIP) {
		for (int y = 0; y < size; y++)
			for (int x = 0; x < size; x++)
				plane[y * stride + x] = (coeffs[y][x] * 128 + (1 << (shift - 1))) >> shift;
		return;
	}
	for (int x = 0; x < size; x++)
		for (int y = 0; y < size; y++) {
			int sum = 64;
			for (int k = 0; k < size; k++)
				sum += coeffs[k][x] * basis(kind, size, k, y);
			middle[y][x] = clamp(sum >> 7, -32768, 32767);
		}
	for (int y = 0; y < size; y++)
		for (int x = 0; x < size; x++) {
			int sum = 1 << (shift - 1);
			for (int k = 0; k < size; k++)
				sum += middle[y][k] * basis(kind, size, k, x);
			plane[y * stride + x] = clamp(sum >> shift, -32768, 32767);
		}
}

static void add(uint16_t *out, const int16_t *residual, int stride, int width, int height, int most)
{
	for (int y = 0; y < height; y++)
		for (int x = 0; x < width; x++)
			out[y * stride + x] = clamp(out[y * stride + x] + residual[y * stride + x], 0, most);
}

// --- intra, 8.4.4.2

static void intra(const HevcHead *head, const HevcIntra *b, uint16_t *plane, int stride, const int16_t *const residual)
{
	static const int8_t ANGLES[35] = { 0, 0, 32, 26, 21, 17, 13, 9, 5, 2, 0, -2, -5, -9, -13, -17, -21, -26, -32, -26, -21, -17, -13, -9, -5, -2, 0, 2, 5, 9,
		13, 17, 21, 26, 32 };
	static const int16_t INVERSE[15] = { -4096, -1638, -910, -630, -482, -390, -315, -256, -315, -390, -482, -630, -910, -1638, -4096 };
	const int log2 = HEVC_WHERE_LOG2(b->where), size = 1 << log2, chroma = b->where >> 22 & 1, mode = b->where >> 24 & 63, most = (1 << head->bits) - 1;
	const int unit = chroma ? 2 : 4, at = HEVC_WHERE_Y(b->where) * stride + HEVC_WHERE_X(b->where);
	uint16_t *const out = plane + at;
	int all[129], smooth[129], *p = all + 64, last = -1;     // p[-1 - i] left of row i, p[0] the corner, p[1 + i] above column i
	bool there[129];

	for (int i = 0; i < 2 * size; i++) {
		there[63 - i] = b->left >> i / unit & 1;
		there[65 + i] = b->up >> i / unit & 1;
		if (there[63 - i])
			p[-1 - i] = out[i * stride - 1];
		if (there[65 + i])
			p[1 + i] = out[i - stride];
	}
	if ((there[64] = b->where >> 30 & 1))
		p[0] = out[-stride - 1];
	const int first = 64 - 2 * size, end = 64 + 2 * size;
	for (int i = first; i <= end && last < 0; i++)
		if (there[i])
			last = i;
	const int start = last < 0 ? 1 << (head->bits - 1) : all[last];
	for (int i = first; i <= end; i++)
		if (!there[i])
			all[i] = i == first ? start : all[i - 1];

	if (!chroma && mode != 1 && size != 4) {
		const int from_flat = abs(mode - 26) < abs(mode - 10) ? abs(mode - 26) : abs(mode - 10);
		if (mode == 0 || from_flat > (size == 8 ? 7 : size == 16 ? 1 : 0)) {
			const int near = 1 << (head->bits - 5);
			const bool strong = head->flags & HEVC_HEAD_STRONG && size == 32 && abs(p[0] + p[64] - 2 * p[32]) < near && abs(p[0] + p[-64] - 2 * p[-32]) < near;
			smooth[first] = all[first];
			smooth[end] = all[end];
			for (int i = first + 1; i < end; i++)
				smooth[i] = (all[i - 1] + 2 * all[i] + all[i + 1] + 2) >> 2;
			if (strong)
				for (int i = 0; i < 64; i++) {
					smooth[64 + i] = ((64 - i) * p[0] + i * p[64] + 32) >> 6;
					smooth[64 - i] = ((64 - i) * p[0] + i * p[-64] + 32) >> 6;
				}
			p = smooth + 64;
		}
	}

	if (mode == 0) {
		for (int y = 0; y < size; y++)
			for (int x = 0; x < size; x++)
				out[y * stride + x] = ((size - 1 - x) * p[-1 - y] + (x + 1) * p[1 + size] + (size - 1 - y) * p[1 + x] + (y + 1) * p[-1 - size] + size) >> (log2 + 1);
	} else if (mode == 1) {
		int sum = size;
		for (int i = 0; i < size; i++)
			sum += p[1 + i] + p[-1 - i];
		sum >>= log2 + 1;
		for (int y = 0; y < size; y++)
			for (int x = 0; x < size; x++)
				out[y * stride + x] = sum;
		if (!chroma && size < 32) {
			for (int i = 1; i < size; i++) {
				out[i] = (p[1 + i] + 3 * sum + 2) >> 2;
				out[i * stride] = (p[-1 - i] + 3 * sum + 2) >> 2;
			}
			out[0] = (p[-1] + 2 * sum + p[1] + 2) >> 2;
		}
	} else {
		const bool upright = mode >= 18;
		const int angle = ANGLES[mode], way = upright ? 1 : -1;
		int line[97], *const ref = line + 32;
		for (int i = 0; i <= 2 * size; i++)
			ref[i] = p[way * i];
		if (angle < 0)
			for (int i = -1; i >= size * angle >> 5; i--)
				ref[i] = p[-way * ((i * INVERSE[mode - 11] + 128) >> 8)];
		for (int k = 0; k < size; k++) {
			const int whole = (k + 1) * angle >> 5, part = (k + 1) * angle & 31;
			for (int i = 0; i < size; i++) {
				const int v = part ? ((32 - part) * ref[i + whole + 1] + part * ref[i + whole + 2] + 16) >> 5 : ref[i + whole + 1];
				out[upright ? k * stride + i : i * stride + k] = v;
			}
		}
		if (!angle && !chroma && size < 32)
			for (int i = 0; i < size; i++)
				out[upright ? i * stride : i] = clamp(p[way] + ((p[-way * (1 + i)] - p[0]) >> 1), 0, most);
	}
	add(out, residual + at, stride, size, size, most);
}

// --- the loop filter, 8.7.2.5

// p: the first sample past the edge; over: from one line across the edge to the next; along: from one of the lines to the next
static void filter_luma(uint16_t *p, int over, int along, int beta, int tc, int most)
{
#define P(i, line) p[(line) * along - (1 + (i)) * over]
#define Q(i, line) p[(line) * along + (i) * over]
	const int dp0 = abs(P(2, 0) - 2 * P(1, 0) + P(0, 0)), dp3 = abs(P(2, 3) - 2 * P(1, 3) + P(0, 3));
	const int dq0 = abs(Q(2, 0) - 2 * Q(1, 0) + Q(0, 0)), dq3 = abs(Q(2, 3) - 2 * Q(1, 3) + Q(0, 3));
	bool strong = true;
	if (dp0 + dq0 + dp3 + dq3 >= beta)
		return;
	for (int line = 0; line < 4; line += 3)
		strong = strong && 2 * (line ? dp3 + dq3 : dp0 + dq0) < beta >> 2 && abs(P(3, line) - P(0, line)) + abs(Q(0, line) - Q(3, line)) < beta >> 3
			&& abs(P(0, line) - Q(0, line)) < (5 * tc + 1) >> 1;
	const bool more_p = dp0 + dp3 < (beta + (beta >> 1)) >> 3, more_q = dq0 + dq3 < (beta + (beta >> 1)) >> 3;
	for (int k = 0; k < 4; k++) {
		const int p0 = P(0, k), p1 = P(1, k), p2 = P(2, k), p3 = P(3, k), q0 = Q(0, k), q1 = Q(1, k), q2 = Q(2, k), q3 = Q(3, k);
		if (strong) {
			P(0, k) = clamp((p2 + 2 * p1 + 2 * p0 + 2 * q0 + q1 + 4) >> 3, p0 - 2 * tc, p0 + 2 * tc);
			P(1, k) = clamp((p2 + p1 + p0 + q0 + 2) >> 2, p1 - 2 * tc, p1 + 2 * tc);
			P(2, k) = clamp((2 * p3 + 3 * p2 + p1 + p0 + q0 + 4) >> 3, p2 - 2 * tc, p2 + 2 * tc);
			Q(0, k) = clamp((p1 + 2 * p0 + 2 * q0 + 2 * q1 + q2 + 4) >> 3, q0 - 2 * tc, q0 + 2 * tc);
			Q(1, k) = clamp((p0 + q0 + q1 + q2 + 2) >> 2, q1 - 2 * tc, q1 + 2 * tc);
			Q(2, k) = clamp((p0 + q0 + q1 + 3 * q2 + 2 * q3 + 4) >> 3, q2 - 2 * tc, q2 + 2 * tc);
			continue;
		}
		int delta = (9 * (q0 - p0) - 3 * (q1 - p1) + 8) >> 4;
		if (abs(delta) >= tc * 10)
			continue;
		delta = clamp(delta, -tc, tc);
		P(0, k) = clamp(p0 + delta, 0, most);
		Q(0, k) = clamp(q0 - delta, 0, most);
		if (more_p)
			P(1, k) = clamp(p1 + clamp((((p2 + p0 + 1) >> 1) - p1 + delta) >> 1, -(tc >> 1), tc >> 1), 0, most);
		if (more_q)
			Q(1, k) = clamp(q1 + clamp((((q2 + q0 + 1) >> 1) - q1 - delta) >> 1, -(tc >> 1), tc >> 1), 0, most);
	}
}

static void filter_chroma(uint16_t *p, int over, int along, int tc, int most)
{
	for (int k = 0; k < 4 && tc; k++) {
		const int p0 = P(0, k), q0 = Q(0, k), delta = clamp(((q0 - p0) * 4 + P(1, k) - Q(1, k) + 4) >> 3, -tc, tc);
		P(0, k) = clamp(p0 + delta, 0, most);
		Q(0, k) = clamp(q0 - delta, 0, most);
	}
#undef P
#undef Q
}

static void filter(const HevcPicture *in, HevcPlanes *out)
{
	const int more = in->head->bits - 8, most = (1 << in->head->bits) - 1;
	const HevcEdge *e = in->edges;
	for (int list = 0; list < HEVC_EDGE_LISTS; list++)
		for (uint32_t n = 0; n < in->head->edges[list]; n++, e++) {
			const bool down = list & 1;
			const int stride = out->width >> (list >> 1), x = down ? (*e & 1023) * 4 : (*e & 511) * 8, y = down ? (*e >> 10 & 511) * 8 : (*e >> 9 & 1023) * 4;
			const int over = down ? stride : 1, along = down ? 1 : stride;
			if (list < HEVC_CHROMA_ACROSS)
				filter_luma(out->plane[0] + y * stride + x, over, along, (*e >> 19 & 127) << more, (*e >> 26 & 31) << more, most);
			else
				for (int c = 0; c < 2; c++)
					filter_chroma(out->plane[1 + c] + y * stride + x, over, along, (*e >> (19 + 5 * c) & 31) << more, most);
		}
}

// --- sample adaptive offset, 8.7.3

static int sign(int v)
{
	return (v > 0) - (v < 0);
}

static int offsets(const HevcPicture *in, HevcPlanes *out)
{
	static const int8_t BESIDE[4][2] = { { 1, 0 }, { 0, 1 }, { 1, 1 }, { -1, 1 } };
	const int log2 = in->head->log2_ctb, across = (out->width + (1 << log2) - 1) >> log2, most = (1 << in->head->bits) - 1;
	for (int c = 0; c < 3; c++) {
		const int width = out->width >> !!c, height = out->height >> !!c, side = log2 - !!c;
		uint16_t *const from = malloc(sizeof(uint16_t) * width * height);
		if (!from)
			return -1;
		memcpy(from, out->plane[c], sizeof(uint16_t) * width * height);
		for (int y = 0; y < height; y++)
			for (int x = 0; x < width; x++) {
				const HevcSao *const s = &in->saos[(y >> side) * across + (x >> side)][c];
				const int v = from[y * width + x];
				int offset = 0;
				if (s->type == 1) {
					const int band = ((v >> (in->head->bits - 5)) - s->place) & 31;
					offset = band < 4 ? s->offset[band] : 0;
				} else if (s->type == 2) {
					const int dx = BESIDE[s->place][0], dy = BESIDE[s->place][1];
					if (x + dx < 0 || x - dx < 0 || x + dx >= width || x - dx >= width || y - dy < 0 || y + dy >= height)
						continue;
					// the block a neighbour is in, of the 9 with this one in the middle
					const int a = (((y - dy) >> side) - (y >> side) + 1) * 3 + ((x - dx) >> side) - (x >> side) + 1;
					const int b = (((y + dy) >> side) - (y >> side) + 1) * 3 + ((x + dx) >> side) - (x >> side) + 1;
					if ((a != 4 && s->walls >> (a - (a > 4)) & 1) || (b != 4 && s->walls >> (b - (b > 4)) & 1))
						continue;
					const int k = sign(v - from[(y - dy) * width + x - dx]) + sign(v - from[(y + dy) * width + x + dx]);
					offset = k ? s->offset[k < 0 ? k + 2 : k + 1] : 0;
				}
				out->plane[c][y * width + x] = clamp(v + offset, 0, most);
			}
		free(from);
	}
	return 0;
}

void (*hevc_rebuild_after)(int stage, const HevcPlanes *now, int16_t *const *residual);

static void after(int stage, const HevcPlanes *now, int16_t *const *residual)
{
	if (hevc_rebuild_after)
		hevc_rebuild_after(stage, now, residual);
}

int hevc_rebuild(const HevcPicture *in, HevcPlanes *out, const HevcPlanes *const *references)
{
	const int width = out->width, most = (1 << in->head->bits) - 1;
	int16_t *rest[3];
	int error = 0;
	for (int c = 0; c < 3; c++) {
		const int samples = (width >> !!c) * (out->height >> !!c);
		rest[c] = calloc(samples, sizeof(int16_t));
		for (int i = 0; i < samples; i++)
			out->plane[c][i] = 0x2AA;                   // what nothing wrote shows
	}
	if (!rest[0] || !rest[1] || !rest[2])
		error = -1;
	for (int i = 0; i < in->transform_count && !error; i++) {
		const int c = in->transforms[i].where >> 22 & 3;
		residual(in, &in->transforms[i], rest[c], width >> !!c);
	}
	if (!error)
		error = predict(in, out, references);
	for (int c = 0; c < 3 && !error; c++)
		add(out->plane[c], rest[c], width >> !!c, width >> !!c, out->height >> !!c, most);
	if (!error)
		after(HEVC_AFTER_MOTION, out, rest);
	// The blocks of a level in any order, here the other way round.
	for (int level = 1; level <= in->head->levels && !error; level++)
		for (int i = in->intra_count - 1; i >= 0; i--)
			if (in->intras[i].level == level)
				for (int c = in->intras[i].where >> 22 & 1, k = c ? 2 : 1; k > 0; k--, c++)
					intra(in->head, &in->intras[i], out->plane[c], width >> !!c, rest[c]);
	if (!error) {
		after(HEVC_AFTER_INTRA, out, rest);
		filter(in, out);
		after(HEVC_AFTER_FILTER, out, rest);
		if (in->head->flags & HEVC_HEAD_SAO)
			error = offsets(in, out);
	}
	for (int c = 0; c < 3; c++)
		free(rest[c]);
	return error;
}
