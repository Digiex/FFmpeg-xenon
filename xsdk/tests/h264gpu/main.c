// H.264's residual on the graphics chip (xsdk/gpu): random macroblocks go through the lists and the shaders, and what
// comes back has to be what the standard's own arithmetic, written out below, gives. No stream is decoded.
#include <malloc.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <xsdk/gpu.h>
#include <xsdk/kernel.h>
#include <xsdk/log.h>
#include <xsdk/shader.h>

#include "../../gpu/h264_gpu.h"
#include "test.h"

enum {
	WIDTH = 120,
	HEIGHT = 68,
	MACROBLOCKS = WIDTH * HEIGHT,
	// Elements of four s16: 64 of luma and 32 of chroma a macroblock; and those of the spare one between them.
	CHROMA = (MACROBLOCKS + 1) * 64,
	ELEMENTS = MACROBLOCKS * 96 + 64,
	RESIDUAL_BYTES = ELEMENTS * 8,
	UNTOUCHED = 0x5A5A,
};

typedef struct {
	const char *name;
	int coded, lone, transform8, intra16, dc;  // chances in 256: a block is coded, has one level, ...
	bool weighted;
} Mix;

static H264Gpu gpu;
static H264Records records;
static H264Work work;
static H264Cell *cells;
static H264Mb *mbs;
static int16_t *expected;
static uint32_t state = 0x2545F491;
int checks, failures;

static bool open_gpu(int width, int height)
{
	return h264_gpu_open(&gpu, width, height) && h264_gpu_open_records(&gpu, &records, NULL) && h264_gpu_open_work(&gpu, &work);
}

static void close_gpu(void)
{
	h264_gpu_close_work(&work);
	h264_gpu_close_records(&records);
	h264_gpu_close(&gpu);
}

static uint32_t next_random(void)
{
	state ^= state << 13;
	state ^= state >> 17;
	state ^= state << 5;
	return state;
}

static bool chance(int of_256)
{
	return (int)(next_random() >> 9 & 255) < of_256;
}

double now_ms(void)
{
	struct timespec now;
	(void)clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec * 1000.0 + now.tv_nsec / 1e6;
}

void check(bool good, const char *what)
{
	checks++;
	failures += !good;
	xsdk_log_write("%s: %s", good ? "PASS" : "FAIL", what);
}

// The standard's arithmetic (8.5.12, 8.5.13), a coefficient at a time.

static int norm4(int qp, int row, int column)
{
	static const uint8_t v[6][3] = { { 10, 13, 16 }, { 11, 14, 18 }, { 13, 16, 20 }, { 14, 18, 23 }, { 16, 20, 25 }, { 18, 23, 29 } };
	return v[qp % 6][(row & 1) && (column & 1) ? 2 : (row & 1) || (column & 1) ? 1 : 0];
}

static int norm8(int qp, int row, int column)
{
	static const uint8_t v[6][6] = { { 20, 18, 32, 19, 25, 24 }, { 22, 19, 35, 21, 28, 26 }, { 26, 23, 42, 24, 33, 31 },
		{ 28, 25, 45, 26, 35, 33 }, { 32, 28, 51, 30, 40, 38 }, { 36, 32, 58, 34, 46, 43 } };
	const int r = row % 4, c = column % 4;
	const int kind = !r && !c ? 0 : r % 2 && c % 2 ? 1 : r == 2 && c == 2 ? 2 : (!r && c % 2) || (r % 2 && !c) ? 3
		: (!r && c == 2) || (r == 2 && !c) ? 4 : 5;
	return v[qp % 6][kind];
}

static int shifted(int value, int qp, int full)
{
	const int left = qp / 6 - full;
	return left >= 0 ? value * (1 << left) : (value + (1 << (-left - 1))) >> -left;
}

static void transform4(int d[4][4])
{
	for (int pass = 0; pass < 2; pass++)
		for (int i = 0; i < 4; i++) {
			int *const p[4] = { pass ? &d[0][i] : &d[i][0], pass ? &d[1][i] : &d[i][1], pass ? &d[2][i] : &d[i][2], pass ? &d[3][i] : &d[i][3] };
			const int e = *p[0] + *p[2], f = *p[0] - *p[2], g = (*p[1] >> 1) - *p[3], h = *p[1] + (*p[3] >> 1);
			*p[0] = e + h;
			*p[1] = f + g;
			*p[2] = f - g;
			*p[3] = e - h;
		}
}

static void transform8(int d[8][8])
{
	for (int pass = 0; pass < 2; pass++)
		for (int i = 0; i < 8; i++) {
			int v[8];
			for (int k = 0; k < 8; k++)
				v[k] = pass ? d[k][i] : d[i][k];
			const int a0 = v[0] + v[4], a2 = v[0] - v[4], a4 = (v[2] >> 1) - v[6], a6 = v[2] + (v[6] >> 1);
			const int a1 = -v[3] + v[5] - v[7] - (v[7] >> 1), a3 = v[1] + v[7] - v[3] - (v[3] >> 1);
			const int a5 = -v[1] + v[7] + v[5] + (v[5] >> 1), a7 = v[3] + v[5] + v[1] + (v[1] >> 1);
			const int b0 = a0 + a6, b2 = a2 + a4, b4 = a2 - a4, b6 = a0 - a6;
			const int b1 = a1 + (a7 >> 2), b7 = a7 - (a1 >> 2), b3 = a3 + (a5 >> 2), b5 = (a3 >> 2) - a5;
			const int out[8] = { b0 + b7, b2 + b5, b4 + b3, b6 + b1, b6 - b1, b4 - b3, b2 - b5, b0 - b7 };
			for (int k = 0; k < 8; k++)
				*(pass ? &d[k][i] : &d[i][k]) = out[k];
		}
}

// A 4x4 block's residual to four elements; list is a scaling list's number (intra Y, Cb, Cr, inter Y, Cb, Cr). The
// coefficients are NULL for none, dc is a finished one that takes the first's place or NULL.
static void expect4(int16_t *to, const H264Cell *cell, const int16_t *dc, int list, int qp)
{
	int d[4][4] = { 0 };
	for (int r = 0; r < 4 && cell; r++)
		for (int c = 0; c < 4; c++)
			d[r][c] = shifted(cell->v[4 * c + r] * records.head.scale4[list][4 * r + c] * norm4(qp, r, c), qp, 4);
	if (dc)
		d[0][0] = *dc;
	transform4(d);
	for (int r = 0; r < 4; r++)
		for (int c = 0; c < 4; c++)
			to[4 * r + c] = (d[r][c] + 32) >> 6;
}

static void expect_macroblock(int at)
{
	const H264Mb *const m = &mbs[at];
	const H264Cell *cell = &cells[m->cell];
	const int intra = m->kind != JX_INTER;
	int16_t *const luma = expected + at * 64 * 4, *const chroma = expected + (CHROMA + at * 32) * 4;
	const int16_t *const dcs = m->flags & JX_LUMA_DC ? (cell++)->v : NULL;
	for (int q = 0; q < 4; q++) {
		if (!(m->coded >> 4 * q & 15) && !dcs)
			continue;
		if (m->flags & JX_T8x8) {
			int d[8][8];
			for (int r = 0; r < 8; r++)
				for (int c = 0; c < 8; c++)
					d[r][c] = shifted(cell[c / 2].v[c % 2 * 8 + r] * records.head.scale8[!intra][8 * r + c] * norm8(m->qp, r, c), m->qp, 6);
			transform8(d);
			for (int r = 0; r < 8; r++)
				for (int c = 0; c < 8; c++)
					luma[(q * 16 + c / 4 * 8 + r) * 4 + c % 4] = (d[r][c] + 32) >> 6;
			cell += 4;
			continue;
		}
		for (int k = 0; k < 4; k++) {
			const int b = 4 * q + k;
			expect4(luma + (q * 16 + k % 2 * 8 + k / 2 * 4) * 4, m->coded >> b & 1 ? cell++ : NULL, dcs ? dcs + b : NULL, intra ? 0 : 3, m->qp);
		}
	}
	const int16_t *const chroma_dcs = m->flags & JX_CHROMA_DC ? (cell++)->v : NULL;
	for (int plane = 0; plane < 2; plane++) {
		const int qp = jx_chroma_qp(m->qp + records.slices[0].chroma_qp_offset[plane]);
		for (int q = 0; q < 4; q++) {
			const H264Cell *const own = m->coded_c >> (4 * plane + q) & 1 ? cell++ : NULL;
			if (chroma_dcs || m->coded_c & 0x11 << q)
				expect4(chroma + (q * 8 + plane * 4) * 4, own, chroma_dcs ? chroma_dcs + 4 * plane + q : NULL, (intra ? 1 : 4) + plane, qp);
		}
	}
}

// A level whose scaled value fits 16 bits, as a stream's has to: small ones mostly.
static int random_level(int weight_norm, int qp, int full)
{
	const int most = 30000 / (((weight_norm << qp / 6) >> full) + 1);
	const int limit = chance(230) ? 3 : 2063, bound = most < 1 ? 1 : most < limit ? most : limit;
	return (int)(next_random() % (2 * bound + 1)) - bound;
}

static void random_cell(H264Cell *cell, int size, int qp, int list, bool lone, bool no_dc)
{
	const int wanted = lone ? 1 : 1 + next_random() % (size * size);
	memset(cell, 0, size == 8 ? 128 : 32);
	for (int i = 0; i < wanted; i++) {
		const int at = lone ? 0 : next_random() % (size * size), r = at % size, c = at / size;
		const int by = size == 8 ? records.head.scale8[list][8 * r + c] * norm8(qp, r, c) : records.head.scale4[list][4 * r + c] * norm4(qp, r, c);
		if (at || !no_dc)
			cell[at / 16].v[at % 16] = random_level(by, qp, size == 8 ? 6 : 4) / (lone ? 1 : 4);
	}
}

static int random_macroblock(int at, int cell, const Mix *mix)
{
	H264Mb *const m = &mbs[at];
	const int first = cell;
	memset(m, 0, sizeof(*m));
	m->kind = chance(mix->intra16) ? JX_I16x16 : chance(128) ? JX_INTER : JX_I4x4;
	m->qp = next_random() % 52;
	m->cell = first;
	if (m->kind != JX_I16x16 && chance(mix->transform8)) {
		m->flags = JX_T8x8;
		if (m->kind == JX_I4x4)
			m->kind = JX_I8x8;
	}
	const int intra = m->kind != JX_INTER;
	if (m->kind == JX_INTER)
		memset(m->u.ref[1], -1, 4);
	else if (m->kind != JX_I16x16)
		memset(m->u.pred, m->kind == JX_I4x4 ? 0x22 : 2, 8);
	else
		m->modes = 2;
	if (m->kind == JX_I16x16 && chance(mix->dc)) {
		m->flags |= JX_LUMA_DC;
		for (int i = 0; i < 16; i++)
			cells[cell].v[i] = (int)(next_random() % 16001) - 8000;
		cell++;
	}
	for (int b = 0; b < 16; b++) {
		if (!chance(mix->coded))
			continue;
		if (m->flags & JX_T8x8) {
			if (b % 4)
				continue;
			random_cell(&cells[cell], 8, m->qp, !intra, false, false);
			m->coded |= 15 << b;
			cell += 4;
			continue;
		}
		const bool lone = m->kind != JX_I16x16 && chance(mix->lone);
		random_cell(&cells[cell++], 4, m->qp, intra ? 0 : 3, lone, m->kind == JX_I16x16);
		m->coded |= 1 << b;
		m->dconly |= lone << b;
	}
	if (chance(mix->dc)) {
		m->flags |= JX_CHROMA_DC;
		memset(&cells[cell], 0, 32);
		for (int i = 0; i < 8; i++)
			cells[cell].v[i] = (int)(next_random() % 16001) - 8000;
		cell++;
	}
	for (int b = 0; b < 8; b++) {
		if (!chance(mix->coded / 2))
			continue;
		random_cell(&cells[cell++], 4, jx_chroma_qp(m->qp + records.slices[0].chroma_qp_offset[b / 4]), (intra ? 1 : 4) + b / 4, false, true);
		m->coded_c |= 1 << b;
	}
	return cell;
}

static bool compare(const char *what)
{
	static uint32_t row[32 * 2];
	int wrong = 0;
	for (int at = 0; at < ELEMENTS; at += 32) {
		for (int i = 0; i < 32 * 2; i++)
			row[i] = gpu.residual[at * 2 + i];
		if (!memcmp(row, expected + at * 4, sizeof(row)))
			continue;
		for (int i = 0; i < 32 * 4; i++)
			if (((int16_t *)row)[i] != expected[at * 4 + i] && wrong++ < 4) {
				const int element = at + i / 4, chroma = element >= CHROMA;
				const int spare = !chroma && element >= MACROBLOCKS * 64;
				const H264Mb *const m = &mbs[spare ? 0 : chroma ? (element - CHROMA) / 32 : element / 64];
				xsdk_log_write("  %s element %d value %d: %d, wanted %d (kind %d flags %d qp %d coded %04X %02X dconly %04X)",
					chroma ? "chroma" : "luma", chroma ? (element - CHROMA) % 32 : element % 64, i % 4,
					((int16_t *)row)[i], expected[at * 4 + i], m->kind, m->flags, m->qp, m->coded, m->coded_c, m->dconly);
			}
	}
	if (wrong)
		xsdk_log_write("  %d of %d values wrong", wrong, ELEMENTS * 4);
	check(!wrong, what);
	return !wrong;
}

static void run(const Mix *mix)
{
	memset(&records.head, 0, sizeof(records.head));
	records.head.structure = 3;
	records.head.slices = 1;
	records.head.scaling = mix->weighted;
	for (int i = 0; i < 6 * 16; i++)
		records.head.scale4[i / 16][i % 16] = mix->weighted ? 4 + next_random() % 60 : 16;
	for (int i = 0; i < 2 * 64; i++)
		records.head.scale8[i / 64][i % 64] = mix->weighted ? 4 + next_random() % 60 : 16;
	int cell = 0;
	for (int at = 0; at < MACROBLOCKS; at++)
		cell = random_macroblock(at, cell, mix);
	for (int i = 0; i < ELEMENTS * 2; i++) {
		((uint32_t *)expected)[i] = UNTOUCHED << 16 | UNTOUCHED;
		gpu.residual[i] = UNTOUCHED << 16 | UNTOUCHED;
	}
	for (int at = 0; at < MACROBLOCKS; at++)
		expect_macroblock(at);
	for (int i = 0; i < cell * 8; i++)
		((volatile uint32_t *)records.cells)[i] = ((const uint32_t *)cells)[i];
	const double start = now_ms();
	const int error = h264_gpu_prepare(&gpu, &work, &records);
	const double lists_ms = now_ms() - start;
	if (error) {
		xsdk_log_write("  the lists: error %d", error);
		check(false, mix->name);
		return;
	}
	check(h264_gpu_draw(&gpu, &work, &records, H264_GPU_RESIDUAL) && NT_SUCCESS(xsdk_gpu_wait(xsdk_gpu_fence(), 40000)), "the GPU finishes");
	compare(mix->name);
	xsdk_log_write("| %s | %d cells | GPU %.2f ms, %d draws | CPU: lists %.2f ms |", mix->name, cell, clock_ms(&work, 0, 1),
		work.draws, lists_ms);
}

double clock_ms(const H264Work *g, int from, int to)
{
	return (xsdk_gpu_clock_value(g->clocks + 4 * to) - xsdk_gpu_clock_value(g->clocks + 4 * from)) / 498750.0;
}

static void residual_alone(void)
{
	static const Mix mixes[] = {
		{ "a film's: a tenth of the blocks", 26, 100, 128, 10, 60, false },
		{ "half the blocks", 128, 60, 128, 40, 128, false },
		{ "every block, 4x4", 256, 0, 0, 0, 256, false },
		{ "every block, 8x8", 256, 0, 256, 0, 256, false },
		{ "Intra16x16", 100, 0, 0, 256, 200, false },
		{ "Intra16x16's DCs alone", 0, 0, 0, 256, 256, false },
		{ "half the blocks, scaling lists", 128, 60, 128, 40, 128, true },
		{ "every block, 8x8, once more", 256, 0, 256, 0, 256, false },
	};
	if (!open_gpu(WIDTH, HEIGHT)) {
		check(false, "memory for the residual");
		return;
	}
	mbs = records.mbs;
	cells = malloc(gpu.cell_limit * sizeof(H264Cell));
	expected = memalign(128, RESIDUAL_BYTES);
	records.slices[0].refs[0] = 1;
	records.slices[0].chroma_qp_offset[0] = -2;
	records.slices[0].chroma_qp_offset[1] = 3;
	for (unsigned i = 0; cells && expected && i < sizeof(mixes) / sizeof(mixes[0]); i++)
		run(&mixes[i]);
	free(cells);
	free(expected);
	close_gpu();
}

int main(void)
{
	if (!NT_SUCCESS(xsdk_gpu_open())) {
		check(false, "the GPU");
		return 1;
	}
	if (!streams())
		residual_alone();
	xsdk_log_write("h264gpu: %d checks, %d failures", checks, failures);
	(void)xsdk_gpu_close();
	return failures != 0;
}
