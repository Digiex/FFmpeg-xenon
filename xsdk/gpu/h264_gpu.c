#include "h264_gpu.h"

#include <stdlib.h>

#include <xsdk/gpu.h>
#include <xsdk/kernel.h>

#include "h264_shaders.h"

enum {
	PM4_WAIT_REG_MEM = 0x3C,
	PM4_EVENT_WRITE = 0x46,
	CACHE_FLUSH = 6,
	WAIT_UNTIL = 0x05C8,
	SQ_GPR_MANAGEMENT = 0x0D00,
	COHER_SIZE_HOST = 0x0A2F,
	COHER_BASE_HOST = 0x0A30,
	COHER_STATUS_HOST = 0x0A31,
	COHER_ACTIONS = 0x03000100,
	WAIT_EQUAL = 3,
	WAIT_INTERVAL = 8,
	WAIT_3D_IDLE_CLEAN = 1 << 17,
	PAGE = 4096,
	BYTES4 = 2 << 16 | 6 << 8,    // four bytes an element, whole numbers
	SHORTS4 = 3 << 16 | 26 << 8,  // four s16
	SWAP_WORDS = 2,
	ELEMENTS = 96,                // a macroblock
	PARAMETERS = 24,
	XSDK_VERTEX_REGISTERS = 64,
	MOST_POINTS = 65532,          // a draw has 16 bits for them; a multiple of four
	// Constants, as h264_common.py has them.
	OUT = 0,
	SIZE = 1,
	ROWS = 2,
	PLANES = 6,
	SCRATCH_OUT = ROWS,           // the filter's
};

int h264_gpu_vertex_registers = 64;

static uint32_t address_of(const volatile void *memory)
{
	return xsdk_gpu_address((volatile const uint32_t *)memory);
}

static void flush(const volatile void *memory, uint32_t bytes)
{
	const uint32_t address = address_of(memory);
	const uint32_t words[] = {
		// Without the wait the flush overtakes the last shaders, and what they write is missing from the next pass.
		WAIT_UNTIL, WAIT_3D_IDLE_CLEAN,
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

// How the GPU's 128 registers a shader unit's lane are shared: vertex shaders' in bits 12 to 19, pixel shaders' in 4 to 11. xsdk
// gives each 64, and then a shader with more than 32 runs half as fast. Written once it changes nothing on the devkit
// (tests/gpucost), so it is changed a register at a time, as xsdk's set-up does, which took 0.7 ms more a film's picture. What else
// draws needs xsdk's own share back.
static void share_registers(int from, int to)
{
	for (int i = from; i != to;) {
		i += to > from ? 1 : -1;
		const uint32_t split = i << 12 | (128 - i) << 4;
		volatile uint32_t *const packets = xsdk_gpu_reserve(13);
		packets[0] = WAIT_UNTIL;
		packets[1] = WAIT_3D_IDLE_CLEAN;
		packets[2] = 7 << 16 | 1 << 15 | SQ_GPR_MANAGEMENT;
		for (int k = 0; k < 8; k++)
			packets[3 + k] = split | 1;
		packets[11] = SQ_GPR_MANAGEMENT;
		packets[12] = split;
	}
}

static void set_out_at(uint32_t constant, const volatile void *memory, uint32_t format, uint32_t elements)
{
	const union { uint32_t words[4]; float floats[4]; } stream = { { 0x40000000 | address_of(memory) >> 2, 0x4B000000,
		0x4B000000 | format | SWAP_WORDS, 0x4B000000 | elements } };
	xsdk_gpu_set_vertex_constants(constant, stream.floats, 1);
}

static void set_out(const volatile void *memory, uint32_t format, uint32_t elements)
{
	set_out_at(OUT, memory, format, elements);
}

#define ALIGNED(n, to) (((n) + (to) - 1) & ~((uint32_t)(to) - 1))

static void set_rows(uint32_t pitch, uint32_t other, uint32_t first)
{
	float c[5][4];
	for (int i = 0; i < 16; i++)
		c[i / 4][i % 4] = i * (pitch / 4);
	c[4][0] = other / 4;
	c[4][1] = pitch / 4;
	c[4][2] = first / 4;
	c[4][3] = 0;
	xsdk_gpu_set_vertex_constants(ROWS, c[0], 5);
}

static void set_stream(uint32_t stream, const volatile void *memory, uint32_t bytes)
{
	xsdk_gpu_set_vertices(stream, address_of(memory), bytes);
}

static bool draw(H264Gpu *g, int shader, const volatile uint32_t *entries, uint32_t words, uint32_t points)
{
	if (!points)
		return true;
	if (shader < 0)
		return false;
	if (!g->loaded[shader]) {
		if (!NT_SUCCESS(xsdk_shader_load(&g->shaders[shader], sh_code[shader].words, sh_code[shader].bytes)))
			return false;
		g->loaded[shader] = true;
	}
	xsdk_gpu_set_shaders(&g->shaders[shader], &g->pixel);
	// Shaders with entries take one, or a quarter of one, a point.
	for (uint32_t at = 0; at < points; at += MOST_POINTS) {
		const uint32_t count = points - at < MOST_POINTS ? points - at : MOST_POINTS;
		if (entries) {
			const uint32_t skipped = (uint64_t)words * at / points;
			set_stream(0, entries + skipped, (words - skipped) * 4);
		}
		else if (at)
			return false;
		xsdk_gpu_draw(XSDK_PRIMITIVE_POINT_LIST, count);
		g->work->draws++;
	}
	return true;
}

// The words around a plane, four an entry: where to, from where, h264_filter.py's border().
static uint32_t *border(uint32_t *to, uint32_t first, uint32_t pitch, int width, int height, int pad)
{
	for (int y = -pad; y < height + pad; y++) {
		const int from = y < 0 ? 0 : y >= height ? height - 1 : y;
		const uint32_t there = (first + y * (int)pitch) / 4, here = (first + from * pitch) / 4;
		for (int x = -pad; x < 0; x += 16, to += 3) {
			to[0] = there + x / 4;
			to[1] = here;
			to[2] = 1;
		}
		if (y != from)
			for (int x = 0; x < (width & ~15); x += 16, to += 3) {
				to[0] = there + x / 4;
				to[1] = here + x / 4;
				to[2] = 0;
			}
		if (width & 15) {
			to[0] = there + (width & ~15) / 4;
			to[1] = here + (width & ~15) / 4;
			to[2] = 3;
			to += 3;
		}
		const int across = (width + 15) & ~15;
		for (int x = across; x < across + pad; x += 16, to += 3) {
			to[0] = there + x / 4;
			to[1] = here + width / 4 - 4;
			to[2] = 2;
		}
	}
	return to;
}

bool h264_gpu_open(H264Gpu *g, int width, int height)
{
	const int n = width * height;
	memset(g, 0, sizeof(*g));
	if (n > 16384 || width < 2)  // JX_SOME, and u16 macroblocks times four
		return false;
	g->width = width;
	g->height = height;
	g->count = n;
	// Each plane, its borders with it, is a linear texture as it lies: H264_GPU_ROW and H264_GPU_PLANE.
	g->luma_pitch = ALIGNED(width * 16 + 2 * JX_LUMA_PAD, H264_GPU_ROW);
	g->chroma_pitch = ALIGNED(width * 8 + 2 * JX_CHROMA_PAD, H264_GPU_ROW);
	const uint32_t luma_bytes = ALIGNED(g->luma_pitch * (height * 16 + 2 * JX_LUMA_PAD), H264_GPU_PLANE);
	const uint32_t chroma_bytes = ALIGNED(g->chroma_pitch * (height * 8 + 2 * JX_CHROMA_PAD), H264_GPU_PLANE);
	g->luma_first = g->luma_pitch * JX_LUMA_PAD + JX_LUMA_PAD;
	g->cb_first = luma_bytes + g->chroma_pitch * JX_CHROMA_PAD + JX_CHROMA_PAD;
	g->cr_first = g->cb_first + chroma_bytes;
	g->frame_bytes = luma_bytes + 2 * chroma_bytes;
	g->elements = (n + 1) * ELEMENTS;
	g->cell_limit = n * JX_CELLS_PER_MB;
	const uint32_t borders = (height * 16 + 2 * JX_LUMA_PAD) * 4 + 2 * JX_LUMA_PAD * width
		+ 2 * ((height * 8 + 2 * JX_CHROMA_PAD) * 3 + 2 * JX_CHROMA_PAD * (width / 2));
	const bool good = (g->shaders = calloc(SH_COUNT, sizeof(XsdkShader))) && (g->loaded = calloc(SH_COUNT, sizeof(bool)))
		&& (g->residual = xsdk_gpu_alloc(g->elements * 8)) && (g->picture = xsdk_gpu_alloc(g->elements * 4))
		&& (g->tables = xsdk_gpu_alloc(52 * 32)) && (g->fixed = xsdk_gpu_alloc(borders * 3 * 4))
		&& (g->parameters = xsdk_gpu_alloc((n + 1) * PARAMETERS * 4)) && (g->scratch = xsdk_gpu_alloc(n * 64 * 4)) && NT_SUCCESS(xsdk_shader_load(&g->pixel, sh_pixel, sizeof(sh_pixel)));
	if (!good) {
		h264_gpu_close(g);
		return false;
	}
	jx_filter_tables((float *)g->tables);
	// The spare macroblock's, for neighbours that don't exist: no strengths.
	for (int i = 0; i < PARAMETERS; i++)
		g->parameters[n * PARAMETERS + i] = 0;
	uint32_t *to = (uint32_t *)g->fixed;
	to = border(to, g->luma_first, g->luma_pitch, width * 16, height * 16, JX_LUMA_PAD);
	to = border(to, g->cb_first, g->chroma_pitch, width * 8, height * 8, JX_CHROMA_PAD);
	to = border(to, g->cr_first, g->chroma_pitch, width * 8, height * 8, JX_CHROMA_PAD);
	g->border_count = (to - (uint32_t *)g->fixed) / 3;
	__asm__ volatile("sync" ::: "memory");
	return true;
}

void h264_gpu_close(H264Gpu *g)
{
	volatile uint32_t *const memory[] = { g->residual, g->picture, g->tables, g->fixed, g->parameters, g->scratch };
	for (unsigned i = 0; i < sizeof(memory) / sizeof(memory[0]); i++)
		if (memory[i])
			xsdk_gpu_free(memory[i]);
	for (int i = 0; i < JX_PICTURES; i++)
		if (g->frames[i])
			xsdk_gpu_free(g->frames[i]);
	for (int i = 0; g->loaded && i < SH_COUNT; i++)
		if (g->loaded[i])
			xsdk_shader_free(&g->shaders[i]);
	if (g->pixel.microcode)
		xsdk_shader_free(&g->pixel);
	free(g->shaders);
	free(g->loaded);
	memset(g, 0, sizeof(*g));
}

H264Cell *h264_gpu_alloc_cells(const H264Gpu *g)
{
	H264Cell *const cells = (H264Cell *)xsdk_gpu_alloc((g->cell_limit + 1) * sizeof(H264Cell));
	for (int i = 0; cells && i < 8; i++)
		((volatile uint32_t *)&cells[g->cell_limit])[i] = 0;
	return cells;
}

bool h264_gpu_open_records(const H264Gpu *g, H264Records *r, H264Cell *cells)
{
	memset(r, 0, sizeof(*r));
	if (!(r->slices = calloc(JX_MAX_SLICES, sizeof(H264Slice))) || !(r->mbs = calloc(g->count, sizeof(H264Mb)))
		|| !(r->fines = calloc(g->count, sizeof(H264Fine)))
		|| !(r->cells = cells ? cells : h264_gpu_alloc_cells(g))) {
		h264_gpu_close_records(r);
		return false;
	}
	r->shared = cells != NULL;
	return true;
}

void h264_gpu_close_records(H264Records *r)
{
	if (!r->shared)
		xsdk_gpu_free((volatile uint32_t *)r->cells);
	free(r->slices);
	free(r->mbs);
	free(r->fines);
	memset(r, 0, sizeof(*r));
}

bool h264_gpu_open_work(const H264Gpu *g, H264Work *w)
{
	memset(w, 0, sizeof(*w));
	if (!(w->list_memory = xsdk_gpu_alloc(jx_list_bytes(g->width, g->height)))
		|| !(w->vectors = xsdk_gpu_alloc(g->count * (64 + 128))) || !(w->scale = xsdk_gpu_alloc(JX_SCALE_FLOATS * 4))
		|| !(w->clocks = xsdk_gpu_alloc(H264_GPU_CLOCKS * 16))
		|| !jx_attach(&w->lists, g->width, g->height, g->luma_pitch, g->chroma_pitch, g->cell_limit, (void *)w->list_memory)) {
		h264_gpu_close_work(w);
		return false;
	}
	return true;
}

void h264_gpu_close_work(H264Work *w)
{
	jx_detach(&w->lists);
	xsdk_gpu_free(w->list_memory);
	xsdk_gpu_free(w->vectors);
	xsdk_gpu_free(w->scale);
	xsdk_gpu_free(w->clocks);
	memset(w, 0, sizeof(*w));
}

volatile uint32_t *h264_gpu_frame(H264Gpu *g, int number)
{
	if (number < 0 || number >= JX_PICTURES)
		return NULL;
	if (!g->frames[number])
		g->frames[number] = xsdk_gpu_alloc(g->frame_bytes);
	return g->frames[number];
}

int h264_gpu_prepare(H264Gpu *g, H264Work *w, const H264Records *r)
{
	const int error = jx_build(&w->lists, &r->head, r->slices, r->mbs, r->fines);
	if (error)
		return error;
	if (!h264_gpu_frame(g, r->head.target))
		return -1;
	for (int i = 0; i < w->lists.references; i++)
		if (!h264_gpu_frame(g, w->lists.pictures[i]))
			return -1;
	if (!w->scaled || r->head.scaling != w->scale_of.scaling || memcmp(r->head.scale4, w->scale_of.scale4, 96)
		|| memcmp(r->head.scale8, w->scale_of.scale8, 128)) {
		jx_scale(&r->head, (float *)w->scale);
		w->scale_of = r->head;
		w->scaled = true;
	}
	w->filtered = 0;
	for (int i = 0; i < g->count; i++)
		w->filtered += !w->lists.quiet[i];
	memcpy((void *)w->vectors, r->mbs, g->count * sizeof(H264Mb));
	memcpy((void *)(w->vectors + g->count * 16), r->fines, r->head.fines * sizeof(H264Fine));
	__asm__ volatile("sync" ::: "memory");
	return 0;
}

static bool draw_residual(H264Gpu *g)
{
	// By h264_lists.h's kinds: their shaders, dwords an entry and memory.
	static const int16_t kinds[2][JX_RESIDUAL_KINDS] = {
		{ SH_T4, SH_T4ONE, SH_T4VAL, SH_T4DC, SH_T8, SH_T8DC, SH_C4DC, SH_C4 },
		{ SH_T4_W, SH_T4ONE, SH_T4VAL, SH_T4DC_W, SH_T8_W, SH_T8DC, SH_C4DC, SH_C4_W },
	};
	static const uint8_t words[JX_RESIDUAL_KINDS] = { 2, 2, 2, 3, 2, 2, 2, 4 };
	const JxLists *const l = &g->work->lists;
	const uint32_t *const from[JX_RESIDUAL_KINDS] = { l->t4a, l->t4a, l->t4b, l->t4b, l->t8, l->t8, l->c4, l->c4 };
	const bool weighted = g->records->head.scaling;
	bool good = true;
	set_out(g->residual, SHORTS4, g->elements);
	set_stream(1, g->records->cells, (g->cell_limit + 1) * sizeof(H264Cell));
	set_stream(2, g->work->scale, JX_SCALE8 * 4);
	set_stream(3, g->work->scale + (weighted ? JX_SCALE8W : JX_SCALE8), (weighted ? 104 * 64 : 104 * 8) * 4);
	for (int k = 0; k < JX_RESIDUAL_KINDS; k++) {
		const uint32_t count = l->residual_count[k];
		good = draw(g, kinds[weighted][k], from[k] + l->residual_first[k] * words[k], count * words[k], count) && good;
	}
	flush(g->residual, g->elements * 8);
	return good;
}

static bool draw_motion(H264Gpu *g)
{
	const JxLists *const l = &g->work->lists;
	bool good = true;
	for (int second = 0; second < 2; second++) {
		int drawn = 0;
		for (int plane = 0; plane < 2; plane++) {
			if (plane)
				set_rows(g->chroma_pitch, g->cr_first - g->cb_first, 0);
			else
				set_rows(g->luma_pitch, 0, 0);
			for (int fine = 0; fine < 2; fine++) {
				const int group = fine * 2 + second, count = plane ? l->chroma_draw_count[group] : l->luma_draw_count[group];
				const uint32_t words = !plane ? 2 : fine ? 7 : 3;
				for (int i = 0; i < count; i++) {
					const JxDraw *const d = plane ? &l->chroma_draws[group][i] : &l->luma_draws[group][i];
					if (!i || d[-1].picture != d->picture) {
						// Lists count from the plane's first word, with what surrounds it.
						const uint32_t first = plane ? g->cb_first - g->chroma_pitch * JX_CHROMA_PAD - JX_CHROMA_PAD : 0;
						set_stream(1, g->frames[d->picture] + first / 4, g->frame_bytes - first);
					}
					good = draw(g, plane ? sh_chroma[fine][d->key] : sh_luma[fine][d->key], (plane ? l->chroma : l->luma) + d->first,
						d->count * words, d->count) && good;
					drawn++;
				}
			}
		}
		if (drawn)
			flush(g->picture, g->elements * 4);
	}
	return good;
}

static bool draw_intra(H264Gpu *g)
{
	static const int16_t kinds[4] = { SH_I4, SH_I8, SH_I16, SH_PCM }, chroma[2] = { SH_IC, SH_PCM_CHROMA };
	const JxLists *const l = &g->work->lists;
	bool good = true;
	for (int i = 0; i < l->levels; i++) {
		const JxLevel *const level = &l->level[i];
		for (int k = 0; k < 4; k++)
			good = draw(g, kinds[k], l->intra + 2 * level->luma[k][0], 2 * level->luma[k][1], level->luma[k][1]) && good;
		for (int k = 0; k < 2; k++)
			good = draw(g, chroma[k], l->intra_chroma + 2 * level->chroma[k][0], 2 * level->chroma[k][1], 4 * level->chroma[k][1]) && good;
		flush(g->picture, g->elements * 4);
	}
	return good;
}

static bool draw_strengths(H264Gpu *g)
{
	const int first = g->work->lists.two_lists ? SH_STRENGTHS2_0 : SH_STRENGTHS1_0;
	set_out(g->parameters, BYTES4, g->count * PARAMETERS);
	set_stream(1, g->work->vectors, g->count * 192);
	set_stream(2, g->tables, 52 * 32);
	const bool good = draw(g, first, g->work->lists.filter, g->count * JX_FILTER_WORDS, g->count)
		&& draw(g, first + 1, g->work->lists.filter, g->count * JX_FILTER_WORDS, g->count);
	flush(g->parameters, g->count * PARAMETERS * 4);
	return good;
}

static bool draw_filter(H264Gpu *g)
{
	// h264_filter.py's passes: luma's shader and its points a macroblock, then chroma's, and whether SCRATCH is written.
	static const struct { int16_t luma, points, chroma, chroma_points; bool scratch; } passes[] = {
		{ SH_FILTER_1, 4, SH_FILTER_1C, 2, true },
		{ SH_FILTER_2, 1, SH_FILTER_2C, 1, true },
		{ SH_FILTER_3, 1, SH_FILTER_3C, 1, false },
		{ SH_FILTER_4, 4, SH_FILTER_4C, 1, false },
		{ SH_FILTER_5, 3, SH_FILTER_5C, 1, true },
		{ SH_FILTER_6, 3, -1, 0, false },
	};
	bool good = true;
	if (!g->work->filtered)
		return true;
	set_out(g->picture, BYTES4, g->elements);
	set_out_at(SCRATCH_OUT, g->scratch, BYTES4, g->count * 64);
	set_stream(1, g->parameters, (g->count + 1) * PARAMETERS * 4);
	set_stream(3, g->picture, g->elements * 4);
	set_stream(4, g->scratch, g->count * 64 * 4);
	for (unsigned i = 0; i < sizeof(passes) / sizeof(passes[0]); i++) {
		good = draw(g, passes[i].luma, NULL, 0, g->count * passes[i].points) && good;
		good = draw(g, passes[i].chroma, NULL, 0, g->count * passes[i].chroma_points) && good;
		flush(g->picture, g->elements * 4);
		if (passes[i].scratch)
			flush(g->scratch, g->count * 64 * 4);
	}
	return good;
}

static bool draw_place(H264Gpu *g)
{
	volatile uint32_t *const frame = g->frames[g->records->head.target];
	set_out(frame, BYTES4, g->frame_bytes / 4);
	set_stream(3, g->picture, g->elements * 4);
	set_rows(g->luma_pitch, 0, g->luma_first);
	bool good = draw(g, SH_PLACE_LUMA, NULL, 0, g->count * 4);
	set_rows(g->chroma_pitch, g->cr_first - g->cb_first, g->cb_first);
	good = draw(g, SH_PLACE_CHROMA, NULL, 0, g->count * 4) && good;
	flush(frame, g->frame_bytes);
	set_stream(3, frame, g->frame_bytes);
	good = draw(g, SH_BORDER, g->fixed, g->border_count * 3, g->border_count) && good;
	flush(frame, g->frame_bytes);
	return good;
}

static void set_pictures(H264Gpu *g)
{
	set_out(g->picture, BYTES4, g->elements);
	set_stream(2, g->residual, g->elements * 8);
	set_stream(3, g->picture, g->elements * 4);
	set_stream(4, g->work->lists.weight_of, g->count * 8);
	set_stream(5, g->work->lists.weights, JX_WEIGHTS * 48);
}

bool h264_gpu_draw(H264Gpu *g, H264Work *work, const H264Records *records, int stages)
{
	g->work = work;
	g->records = records;
	const float size[4] = { (g->count + 1) * 64, g->width, g->count, 1.0f / g->width };
	bool good = true;
	int clock = 0;
#define TIME() xsdk_gpu_write_clock(address_of(g->work->clocks + 4 * clock++), true)
	g->work->draws = 0;
	if (!g->drawn) {
		// What h264_gpu_open wrote: here, as commands are only for whom the caller lets write them, and opening needs no lock.
		xsdk_gpu_invalidate(address_of(g->fixed), g->border_count * 3 * 4);
		xsdk_gpu_invalidate(address_of(g->tables), 52 * 32);
		xsdk_gpu_invalidate(address_of(g->parameters), (g->count + 1) * PARAMETERS * 4);
		g->drawn = true;
	}
	xsdk_gpu_invalidate(address_of(g->work->list_memory), jx_list_bytes(g->width, g->height));
	xsdk_gpu_invalidate(address_of(g->records->cells), (g->cell_limit + 1) * sizeof(H264Cell));
	xsdk_gpu_invalidate(address_of(g->work->vectors), g->count * 192);
	xsdk_gpu_invalidate(address_of(g->work->scale), JX_SCALE_FLOATS * 4);
	xsdk_gpu_set_target(1280, 720);
	// Nothing goes into eDRAM, where another part of the title may keep its own.
	XsdkBlendState nowhere;
	xsdk_gpu_blend_state(&nowhere, &(XsdkBlend){ .color_source = XSDK_BLEND_ONE, .alpha_source = XSDK_BLEND_ONE });
	xsdk_gpu_set_blend(&nowhere);
	const int registers = h264_gpu_vertex_registers;
	if (registers != XSDK_VERTEX_REGISTERS)
		share_registers(XSDK_VERTEX_REGISTERS, registers);
	xsdk_gpu_set_vertex_constants(SIZE, size, 1);
	xsdk_gpu_set_vertex_constants(SH_LITERALS, sh_literals[0], SH_LITERAL_COUNT);
	TIME();
	if (stages & H264_GPU_RESIDUAL)
		good = draw_residual(g) && good;
	TIME();
	if (stages & H264_GPU_PREDICT) {
		set_pictures(g);
		good = draw_motion(g) && good;
	}
	TIME();
	if (stages & H264_GPU_PREDICT) {
		set_stream(1, g->records->cells, (g->cell_limit + 1) * sizeof(H264Cell));
		good = draw_intra(g) && good;
	}
	TIME();
	if (stages & H264_GPU_FILTER)
		good = draw_strengths(g) && good;
	TIME();
	if (stages & H264_GPU_FILTER)
		good = draw_filter(g) && good;
	TIME();
	if (stages & H264_GPU_PLACE)
		good = draw_place(g) && good;
	TIME();
	if (registers != XSDK_VERTEX_REGISTERS)
		share_registers(registers, XSDK_VERTEX_REGISTERS);
#undef TIME
	return good;
}
