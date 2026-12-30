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

#define JX_NO_FAST
#include "../../gpu/h264_lists.h"
#include "../../gpu/h264_shaders.h"

enum {
	WIDTH = 120,
	HEIGHT = 68,
	MACROBLOCKS = WIDTH * HEIGHT,
	// Elements of four s16: 64 of luma and 32 of chroma a macroblock.
	ELEMENTS = MACROBLOCKS * 96,
	RESIDUAL_BYTES = ELEMENTS * 8,
	CELLS = MACROBLOCKS * JX_CELLS_PER_MB + 1,
	PARTS = 4,
	UNTOUCHED = 0x5A5A,
	CLOCK_WORDS = 4,
	PM4_WAIT_REG_MEM = 0x3C,
	PM4_EVENT_WRITE = 0x46,
	CACHE_FLUSH = 6,
	WAIT_UNTIL = 0x05C8,
	COHER_SIZE_HOST = 0x0A2F,
	COHER_BASE_HOST = 0x0A30,
	COHER_STATUS_HOST = 0x0A31,
	COHER_ACTIONS = 0x03000100,
	WAIT_EQUAL = 3,
	WAIT_INTERVAL = 8,
	WAIT_3D_IDLE_CLEAN = 1 << 17,
	PAGE = 4096,
};

typedef struct {
	const char *name;
	int coded, lone, transform8, intra16, dc;  // chances in 256: a block is coded, has one level, ...
	bool weighted;
} Mix;

static XsdkShader shaders[SH_COUNT], pixel;
static volatile uint32_t *residual, *clocks;
static H264Cell *cells;  // in the GPU's memory, as the lists and scales are
static float *scale;
static JxLists lists;
static JxBuilder builder;
static H264Head head;
static H264Slice slice;
static H264Mb *mbs;
static int16_t *expected;
static uint32_t state = 0x2545F491;
static int checks, failures;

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

static double now_ms(void)
{
	struct timespec now;
	(void)clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec * 1000.0 + now.tv_nsec / 1e6;
}

static void check(bool good, const char *what)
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
			d[r][c] = shifted(cell->v[4 * c + r] * head.scale4[list][4 * r + c] * norm4(qp, r, c), qp, 4);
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
	int16_t *const luma = expected + at * 64 * 4, *const chroma = expected + (MACROBLOCKS * 64 + at * 32) * 4;
	const int16_t *const dcs = m->flags & JX_LUMA_DC ? (cell++)->v : NULL;
	for (int q = 0; q < 4; q++) {
		if (!(m->coded >> 4 * q & 15) && !dcs)
			continue;
		if (m->flags & JX_T8x8) {
			int d[8][8];
			for (int r = 0; r < 8; r++)
				for (int c = 0; c < 8; c++)
					d[r][c] = shifted(cell[c / 2].v[c % 2 * 8 + r] * head.scale8[!intra][8 * r + c] * norm8(m->qp, r, c), m->qp, 6);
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
		const int qp = jx_chroma_qp(m->qp + slice.chroma_qp_offset[plane]);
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
		const int by = size == 8 ? head.scale8[list][8 * r + c] * norm8(qp, r, c) : head.scale4[list][4 * r + c] * norm4(qp, r, c);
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
		random_cell(&cells[cell++], 4, jx_chroma_qp(m->qp + slice.chroma_qp_offset[b / 4]), (intra ? 1 : 4) + b / 4, false, true);
		m->coded_c |= 1 << b;
	}
	return cell;
}

static void flush(uint32_t address, uint32_t bytes)
{
	const uint32_t words[] = {
		xsdk_gpu_type3(PM4_EVENT_WRITE, 1), CACHE_FLUSH,
		COHER_STATUS_HOST, COHER_ACTIONS,
		COHER_SIZE_HOST, (bytes + 2 * (PAGE - 1)) & ~(PAGE - 1),
		COHER_BASE_HOST, address & ~(uint32_t)(PAGE - 1),
		xsdk_gpu_type3(PM4_WAIT_REG_MEM, 5), WAIT_EQUAL, COHER_STATUS_HOST, 0, 0x80000000, WAIT_INTERVAL,
		WAIT_UNTIL, WAIT_3D_IDLE_CLEAN,
	};
	volatile uint32_t *const packets = xsdk_gpu_reserve(sizeof(words) / 4);
	for (unsigned i = 0; i < sizeof(words) / 4; i++)
		packets[i] = words[i];
	xsdk_gpu_invalidate(address, bytes);
}

static uint32_t address_of(const void *memory)
{
	return xsdk_gpu_address((volatile uint32_t *)memory);
}

static int draw_residual(bool weighted)
{
	// Kinds in the lists' order: their shaders, dwords an entry and memory.
	static const int kinds[8] = { SH_T4, SH_T4ONE, SH_T4VAL, SH_T4DC, SH_T8, SH_T8DC, SH_C4DC, SH_C4 };
	static const int words[8] = { 2, 2, 2, 3, 2, 2, 2, 4 };
	const uint32_t *const from[8] = { lists.t4a, lists.t4a, lists.t4b, lists.t4b, lists.t8, lists.t8, lists.c4, lists.c4 };
	const uint32_t target = address_of((const void *)residual);
	const union { uint32_t words[4]; float floats[4]; } stream = { { 0x40000000 | target >> 2, 0x4B000000,
		0x4B000000 | 3 << 16 | 26 << 8 | 2, 0x4B000000 | ELEMENTS } };
	const float base[4] = { MACROBLOCKS * 64 };
	int draws = 0;
	xsdk_gpu_set_vertex_constants(0, stream.floats, 1);
	xsdk_gpu_set_vertex_constants(1, base, 1);
	xsdk_gpu_set_vertex_constants(SH_LITERALS, sh_literals[0], SH_LITERAL_COUNT);
	xsdk_gpu_set_vertices(1, address_of(cells), CELLS * sizeof(H264Cell));
	xsdk_gpu_set_vertices(2, address_of(scale), JX_SCALE8 * 4);
	xsdk_gpu_set_vertices(3, address_of(scale + (weighted ? JX_SCALE8W : JX_SCALE8)), weighted ? 128 * 64 * 4 : 128 * 8 * 4);
	for (int k = 0; k < 8; k++) {
		const int own = kinds[k] + (weighted && (k == 0 || k == 3 || k == 4 || k == 7) ? SH_T4_W - SH_T4 : 0);
		for (int part = 0; part < lists.parts; part++) {
			const uint32_t count = lists.part[part].count[k];
			if (!count)
				continue;
			xsdk_gpu_set_shaders(&shaders[own], &pixel);
			xsdk_gpu_set_vertices(0, address_of(from[k] + lists.part[part].first[k] * words[k]), count * words[k] * 4);
			xsdk_gpu_draw(XSDK_PRIMITIVE_POINT_LIST, count);
			draws++;
		}
	}
	flush(target, RESIDUAL_BYTES);
	return draws;
}

static bool compare(const char *what)
{
	static uint32_t row[96 * 2];
	int wrong = 0;
	for (int at = 0; at < ELEMENTS; at += 96) {
		for (int i = 0; i < 96 * 2; i++)
			row[i] = residual[at * 2 + i];
		if (!memcmp(row, expected + at * 4, sizeof(row)))
			continue;
		for (int i = 0; i < 96 * 4; i++)
			if (((int16_t *)row)[i] != expected[at * 4 + i] && wrong++ < 4) {
				const int element = at + i / 4, chroma = element >= MACROBLOCKS * 64;
				const H264Mb *const m = &mbs[chroma ? (element - MACROBLOCKS * 64) / 32 : element / 64];
				xsdk_log_write("  %s element %d value %d: %d, wanted %d (kind %d flags %d qp %d coded %04X %02X dconly %04X)",
					chroma ? "chroma" : "luma", chroma ? (element - MACROBLOCKS * 64) % 32 : element % 64, i % 4,
					((int16_t *)row)[i], expected[at * 4 + i], m->kind, m->flags, m->qp, m->coded, m->coded_c, m->dconly);
			}
	}
	if (wrong)
		xsdk_log_write("  %d of %d values wrong", wrong, ELEMENTS * 4);
	check(!wrong, what);
	return !wrong;
}

static bool run(const Mix *mix)
{
	memset(&head, 0, sizeof(head));
	head.structure = 3;
	head.slices = 1;
	head.scaling = mix->weighted;
	for (int i = 0; i < 6 * 16; i++)
		head.scale4[i / 16][i % 16] = mix->weighted ? 4 + next_random() % 60 : 16;
	for (int i = 0; i < 2 * 64; i++)
		head.scale8[i / 64][i % 64] = mix->weighted ? 4 + next_random() % 60 : 16;
	int cell = 0;
	for (int at = 0; at < MACROBLOCKS; at++)
		cell = random_macroblock(at, cell, mix);
	for (int i = 0; i < ELEMENTS * 2; i++) {
		((uint32_t *)expected)[i] = UNTOUCHED << 16 | UNTOUCHED;
		residual[i] = UNTOUCHED << 16 | UNTOUCHED;
	}
	double start = now_ms();
	for (int at = 0; at < MACROBLOCKS; at++)
		expect_macroblock(at);
	const double plain_ms = now_ms() - start;
	jx_scale(&head, scale, 52);
	start = now_ms();
	const int error = jx_build(&builder, &head, &slice, mbs, NULL, &lists);
	const double lists_ms = now_ms() - start;
	if (error) {
		xsdk_log_write("  the lists: error %d", error);
		check(false, mix->name);
		return true;
	}
	__asm__ volatile("sync" ::: "memory");
	xsdk_gpu_invalidate(address_of(lists.t4a), MACROBLOCKS * (128 + 192 + 32 + 64));
	xsdk_gpu_invalidate(address_of(cells), CELLS * sizeof(H264Cell));
	xsdk_gpu_invalidate(address_of(scale), JX_SCALE_FLOATS * 4);
	xsdk_gpu_set_target(1280, 720);
	xsdk_gpu_write_clock(xsdk_gpu_address(clocks), true);
	const int draws = draw_residual(mix->weighted);
	xsdk_gpu_write_clock(xsdk_gpu_address(clocks + CLOCK_WORDS), true);
	if (!NT_SUCCESS(xsdk_gpu_wait(xsdk_gpu_fence(), 40000))) {
		check(false, "the GPU finishes");
		return false;
	}
	const double gpu_ms = (xsdk_gpu_clock_value(clocks + CLOCK_WORDS) - xsdk_gpu_clock_value(clocks)) / 498750.0;
	compare(mix->name);
	xsdk_log_write("| %s | %d cells | GPU %.2f ms, %d draws | CPU: lists %.2f ms, the plain C %.1f ms |", mix->name, cell, gpu_ms,
		draws, lists_ms, plain_ms);
	return true;
}

// What it costs to let the next draw read what one wrote: the loop filter and intra prediction need that hundreds of
// times a picture, for macroblocks along a diagonal each time. The residual's lists of the last run serve as the draws.
static void time_passes(int passes, int points, uint32_t bytes)
{
	xsdk_gpu_write_clock(xsdk_gpu_address(clocks), true);
	xsdk_gpu_set_shaders(&shaders[SH_T8], &pixel);
	xsdk_gpu_set_vertices(3, address_of(scale + JX_SCALE8), 128 * 8 * 4);
	for (int i = 0; i < passes; i++) {
		xsdk_gpu_set_vertices(0, address_of(lists.t8 + i % 32 * points * 2), points * 8);
		xsdk_gpu_draw(XSDK_PRIMITIVE_POINT_LIST, points);
		if (bytes)
			flush(xsdk_gpu_address(residual), bytes);
	}
	xsdk_gpu_write_clock(xsdk_gpu_address(clocks + CLOCK_WORDS), true);
	if (!NT_SUCCESS(xsdk_gpu_wait(xsdk_gpu_fence(), 40000))) {
		check(false, "the GPU finishes the passes");
		return;
	}
	const double ms = (xsdk_gpu_clock_value(clocks + CLOCK_WORDS) - xsdk_gpu_clock_value(clocks)) / 498750.0;
	xsdk_log_write("| %d passes of %d 8x8 blocks, %u KB flushed after each | %.2f ms |", passes, points, (unsigned)bytes / 1024, ms);
}

int main(void)
{
	static const Mix mixes[] = {
		{ "a film's: a tenth of the blocks", 26, 100, 128, 10, 60, false },
		{ "half the blocks", 128, 60, 128, 40, 128, false },
		{ "every block, 4x4", 256, 0, 0, 0, 256, false },
		{ "every block, 8x8", 256, 0, 256, 0, 256, false },
		{ "Intra16x16", 100, 0, 0, 256, 200, false },
		{ "Intra16x16's DCs alone", 0, 0, 0, 256, 256, false },
		{ "half the blocks, scaling lists", 128, 60, 128, 40, 128, true },
	};
	void *scratch = NULL;
	mbs = calloc(MACROBLOCKS, sizeof(*mbs));
	expected = memalign(128, RESIDUAL_BYTES);
	scratch = memalign(128, jx_attach(&lists, WIDTH, HEIGHT, PARTS, JX_REFS, NULL));
	bool good = mbs && expected && scratch && NT_SUCCESS(xsdk_gpu_open());
	uint8_t *const memory = good ? (uint8_t *)xsdk_gpu_alloc(MACROBLOCKS * (128 + 192 + 32 + 64)) : NULL;
	uint8_t *const other = good ? (uint8_t *)xsdk_gpu_alloc(MACROBLOCKS * (4 + 64 + 16 + 16 + 4 + 16 + 8 + 8) + 4096 * 16) : NULL;
	good = good && memory && other && (residual = xsdk_gpu_alloc(RESIDUAL_BYTES)) && (clocks = xsdk_gpu_alloc(64))
		&& (cells = (H264Cell *)xsdk_gpu_alloc(CELLS * sizeof(H264Cell))) && (scale = (float *)xsdk_gpu_alloc(JX_SCALE_FLOATS * 4));
	good = good && NT_SUCCESS(xsdk_shader_load(&pixel, sh_pixel, sizeof(sh_pixel)));
	for (int i = 0; i < SH_COUNT; i++)
		good = good && NT_SUCCESS(xsdk_shader_load(&shaders[i], sh_code[i].words, sh_code[i].bytes));
	if (!good) {
		xsdk_log_write("FAIL: the GPU, memory or the shaders");
		return 1;
	}
	memset(&cells[CELLS - 1], 0, sizeof(H264Cell));
	jx_attach(&lists, WIDTH, HEIGHT, PARTS, JX_REFS, scratch);
	jx_init(&builder, WIDTH, HEIGHT, CELLS - 1, NULL);
	lists.t4a = (uint32_t *)memory;
	lists.t4b = lists.t4a + MACROBLOCKS * 32;
	lists.t8 = lists.t4b + MACROBLOCKS * 48;
	lists.c4 = lists.t8 + MACROBLOCKS * 8;
	lists.edge = (uint32_t *)other;
	lists.unit = lists.edge + MACROBLOCKS;
	lists.cunit = lists.unit + MACROBLOCKS * 16 + 4096 * 4;
	lists.placeY = lists.cunit + MACROBLOCKS * 4;
	lists.placeC = lists.placeY + MACROBLOCKS * 4;
	lists.item = (uint16_t *)(lists.placeC + MACROBLOCKS);
	lists.weightOf = lists.item + MACROBLOCKS * 8;
	slice.refs[0] = 1;
	slice.chroma_qp_offset[0] = -2;
	slice.chroma_qp_offset[1] = 3;

	bool alive = true;
	for (unsigned i = 0; alive && i < sizeof(mixes) / sizeof(mixes[0]); i++)
		alive = run(&mixes[i]);
	static const Mix whole = { "every block, 8x8, once more", 256, 0, 256, 0, 256, false };
	if (alive && (alive = run(&whole)))
		for (int points = 1; points <= 256; points *= 16) {
			time_passes(500, points, 0);
			time_passes(500, points, PAGE);
			time_passes(500, points, RESIDUAL_BYTES);
		}
	xsdk_log_write("h264gpu: %d checks, %d failures%s", checks, failures, alive ? "" : ", stopped early");
	(void)xsdk_gpu_close();
	return failures != 0 || !alive;
}
