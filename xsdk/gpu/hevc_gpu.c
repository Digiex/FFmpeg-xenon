#include "hevc_gpu.h"

#include <xsdk/log.h>

#include "commands.h"
#include "hevc_shaders.h"

enum {
	// Constants, as hevc_common.py has them.
	OUT = 0,
	SIZE = 1,
	ROWS = 2,
	PLANES = 6,
	DEPTH = 7,
	EXTENT = 9,
	NARROW = 10,
	OVER = 11,
	// Streams.
	UNITS = 0, CELLS = 1, TAPS = 1, OFFSETS = 1, RESIDUAL = 2, REFERENCE = 2, PICTURE = 3, WEIGHTS = 3,
	TAP_ROWS = 12,
};

#define ALIGNED(n, to) (((n) + (to) - 1) & ~((uint32_t)(to) - 1))

uint32_t hevc_gpu_pitch(int width)
{
	return ALIGNED(2 * (width + 2 * HX_PAD), HEVC_GPU_ROW);
}

static bool draw(HevcGpu *g, int shader, const volatile uint32_t *entries, uint32_t words, uint32_t count, uint32_t each)
{
	if (!count)
		return true;
	if (g->stopped)
		return false;
	if (!g->loaded[shader]) {
		if (!NT_SUCCESS(xsdk_shader_load(&g->shaders[shader], sh_code[shader].words, sh_code[shader].bytes)))
			return false;
		g->loaded[shader] = true;
	}
	xsdk_gpu_set_shaders(&g->shaders[shader], &g->pixel);
	for (uint32_t at = 0; at < count; at += MOST_POINTS / 4) {
		const uint32_t some = count - at < MOST_POINTS / 4 ? count - at : MOST_POINTS / 4;
		set_stream(UNITS, entries + at * words, some * words * 4);
		xsdk_gpu_draw(XSDK_PRIMITIVE_POINT_LIST, some * each);
		g->work->draws++;
		if (g->step && !g->step(shader)) {
			g->stopped = true;
			return false;
		}
	}
	return true;
}

static bool draw_run(HevcGpu *g, int shader, const HxRun *run, uint32_t words, uint32_t each)
{
	return draw(g, shader, g->work->memory + run->at, words, run->count, each);
}

static void barrier(HevcGpu *g, const volatile void *memory, uint32_t bytes)
{
	if (g->stopped)
		return;
	flush(memory, bytes);
	g->work->barriers++;
	g->stopped = g->step && !g->step(-1);
}

// Where to, from where in elements of the frame, and how: hevc_filter.py's border().
static volatile uint32_t *border(volatile uint32_t *to, uint32_t first, uint32_t pitch, int width, int height, int rows)
{
	for (int y = -rows; y < height + rows; y++) {
		const int from = hx_clamp(y, 0, height - 1);
		const uint32_t there = (first + y * (int)pitch) / 8, here = (first + from * pitch) / 8;
		for (int x = 0; x < width && y != from; x += 16, to += 3) {
			const int at = x + 16 > width ? width - 16 : x;
			to[0] = there + at / 4;
			to[1] = here + at / 4;
			to[2] = 0;
		}
		to[0] = there - HX_PAD / 4;
		to[1] = here;
		to[2] = 1;
		to[3] = there + width / 4;
		to[4] = here + width / 4 - 1;
		to[5] = 2;
		to += 6;
	}
	return to;
}

// The 32x4 samples each point of show() makes of a plane, from a frame's element and to one of four bytes.
static volatile uint32_t *grid(volatile uint32_t *to, uint32_t first, uint32_t pitch, uint32_t shown_first, uint32_t shown_pitch, int width, int rows)
{
	for (int y = 0; y < rows; y += 4)
		for (int x = 0; x < width; x += 32, to += 2) {
			to[0] = (first + y * pitch) / 8 + x / 4;
			to[1] = (shown_first + y * shown_pitch + x) / 4;
		}
	return to;
}

static void lay_out_shown(HevcGpu *g)
{
	HevcGpuShown *const s = &g->shown;
	s->luma_pitch = ALIGNED(g->width + 2 * HX_PAD, HEVC_GPU_ROW);
	s->chroma_pitch = ALIGNED(g->width / 2 + 2 * HX_CHROMA_ROWS, HEVC_GPU_ROW);
	s->luma_rows = g->height + 2 * HX_PAD;
	s->chroma_rows = g->height / 2 + 2 * HX_CHROMA_ROWS;
	s->planes[1] = ALIGNED(s->luma_pitch * s->luma_rows, HEVC_GPU_PLANE);
	s->planes[2] = s->planes[1] + ALIGNED(s->chroma_pitch * s->chroma_rows, HEVC_GPU_PLANE);
	s->bytes = 2 * s->planes[2] - s->planes[1];
}

static void make_taps(volatile uint32_t *to)
{
	static const int8_t rows[TAP_ROWS][8] = { { 0, 0, 0, 64 }, { -1, 4, -10, 58, 17, -5, 1, 0 }, { -1, 4, -11, 40, 40, -11, 4, -1 },
		{ 0, 1, -5, 17, 58, -10, 4, -1 }, { 0, 64 }, { -2, 58, 10, -2 }, { -4, 54, 16, -2 }, { -6, 46, 28, -4 }, { -4, 36, 36, -4 },
		{ -4, 28, 46, -6 }, { -2, 16, 54, -4 }, { -2, 10, 58, -2 } };
	for (int i = 0; i < TAP_ROWS * 4; i++)
		to[i] = (uint32_t)rows[i / 4][i % 4 * 2] << 16 | (rows[i / 4][i % 4 * 2 + 1] & 0xFFFF);
}

bool hevc_gpu_open(HevcGpu *g, int width, int height, int bits)
{
	memset(g, 0, sizeof(*g));
	if (width & 7 || height & 7 || width < 32 || height < 16 || width > 4096 || height > 4096 || bits < 8 || bits > 12)
		return false;
	g->width = width;
	g->height = height;
	g->bits = bits;
	g->across = width / 8;
	g->down = height / 8;
	g->blocks = g->across * g->down;
	// Each plane, its borders with it, is a linear texture as it lies.
	g->luma_pitch = hevc_gpu_pitch(width);
	g->chroma_pitch = hevc_gpu_pitch(width / 2);
	const uint32_t luma_bytes = ALIGNED(g->luma_pitch * (height + 2 * HX_PAD), HEVC_GPU_PLANE);
	const uint32_t chroma_bytes = ALIGNED(g->chroma_pitch * (height / 2 + 2 * HX_CHROMA_ROWS), HEVC_GPU_PLANE);
	g->luma_first = g->luma_pitch * HX_PAD + 2 * HX_PAD;
	g->cb_first = luma_bytes + g->chroma_pitch * HX_CHROMA_ROWS + 2 * HX_PAD;
	g->cr_first = g->cb_first + chroma_bytes;
	g->frame_bytes = luma_bytes + 2 * chroma_bytes;
	// A row of blocks and some more, as the last blocks' shaders look past them.
	g->elements = g->blocks * 24 + 16 * g->across + 64;
	const uint32_t most = 3 * ((height + 2 * HX_PAD) * 2 + 2 * HX_PAD * (width / 16 + 1)
		+ 2 * ((height / 2 + 2 * HX_CHROMA_ROWS) * 2 + 2 * HX_CHROMA_ROWS * (width / 32 + 1)));
	lay_out_shown(g);
	const uint32_t blocks = (g->shown.luma_pitch / 32) * (g->shown.luma_rows / 4) + 2 * (g->shown.chroma_pitch / 32) * (g->shown.chroma_rows / 4);
	g->shader_count = SH_COUNT;
	const bool good = (g->shaders = calloc(SH_COUNT, sizeof(XsdkShader))) && (g->loaded = calloc(SH_COUNT, sizeof(bool)))
		&& (g->residual = xsdk_gpu_alloc(g->elements * 8)) && (g->picture = xsdk_gpu_alloc(g->elements * 8))
		&& (g->taps = xsdk_gpu_alloc(TAP_ROWS * 16)) && (g->borders = xsdk_gpu_alloc(most * 4))
		&& (g->grid = xsdk_gpu_alloc(blocks * 8))
		&& NT_SUCCESS(xsdk_shader_load(&g->pixel, sh_pixel, sizeof(sh_pixel)));
	if (!good) {
		hevc_gpu_close(g);
		return false;
	}
	make_taps(g->taps);
	volatile uint32_t *to = g->borders;
	to = border(to, g->luma_first, g->luma_pitch, width, height, HX_PAD);
	to = border(to, g->cb_first, g->chroma_pitch, width / 2, height / 2, HX_CHROMA_ROWS);
	to = border(to, g->cr_first, g->chroma_pitch, width / 2, height / 2, HX_CHROMA_ROWS);
	g->border_count = (to - g->borders) / 3;
	const uint32_t chroma[2] = { g->cb_first, g->cr_first };
	to = grid(g->grid, 0, g->luma_pitch, 0, g->shown.luma_pitch, width + 2 * HX_PAD, g->shown.luma_rows);
	g->grid_counts[0] = (to - g->grid) / 2;
	// Chroma's borders are narrower there.
	for (int c = 0; c < 2; c++)
		to = grid(to, chroma[c] - HX_CHROMA_ROWS * g->chroma_pitch - 2 * HX_CHROMA_ROWS, g->chroma_pitch, g->shown.planes[1 + c], g->shown.chroma_pitch,
			width / 2 + 2 * HX_CHROMA_ROWS, g->shown.chroma_rows);
	g->grid_counts[1] = (to - g->grid) / 2 - g->grid_counts[0];
	return true;
}

void hevc_gpu_close(HevcGpu *g)
{
	volatile uint32_t *const memory[] = { g->residual, g->picture, g->taps, g->borders, g->grid };
	for (unsigned i = 0; i < sizeof(memory) / sizeof(memory[0]); i++)
		if (memory[i])
			xsdk_gpu_free(memory[i]);
	for (int i = 0; g->loaded && i < SH_COUNT; i++)
		if (g->loaded[i])
			xsdk_shader_free(&g->shaders[i]);
	if (g->pixel.microcode)
		xsdk_shader_free(&g->pixel);
	free(g->shaders);
	free(g->loaded);
	memset(g, 0, sizeof(*g));
}

bool hevc_gpu_open_work(const HevcGpu *g, HevcGpuWork *w, uint32_t list_dwords, uint32_t most_dwords)
{
	memset(w, 0, sizeof(*w));
	w->memory_dwords = list_dwords;
	w->most_dwords = most_dwords;
	w->sao_bytes = ((g->width + 15) / 16) * ((g->height + 15) / 16) * 24;
	if (!(w->memory = xsdk_gpu_alloc(list_dwords * 4)) || !(w->weights = xsdk_gpu_alloc(HX_WEIGHT_ROWS * 32))
		|| !(w->saos = xsdk_gpu_alloc(w->sao_bytes)) || !(w->clocks = xsdk_gpu_alloc(HEVC_GPU_CLOCKS * 16))
		|| !hx_open(&w->lists, g->width, g->height, w->memory, list_dwords, (volatile float *)w->weights)) {
		hevc_gpu_close_work(w);
		return false;
	}
	w->lists.luma_pitch = g->luma_pitch;
	w->lists.chroma_pitch = g->chroma_pitch;
	w->lists.luma_first = g->luma_first;
	w->lists.cb_first = g->cb_first;
	w->lists.cr_first = g->cr_first;
	return true;
}

void hevc_gpu_close_work(HevcGpuWork *w)
{
	volatile uint32_t *const memory[] = { w->memory, w->weights, w->saos, w->clocks };
	for (unsigned i = 0; i < sizeof(memory) / sizeof(memory[0]); i++)
		if (memory[i])
			xsdk_gpu_free(memory[i]);
	hx_close(&w->lists);
	memset(w, 0, sizeof(*w));
}

// A larger piece of memory for lists that need more than there is; what they held is gone. 0, or why not.
static int grow_lists(HevcGpuWork *w)
{
	// Lists that don't fit say what they had counted until then, which may be too little still.
	const uint64_t wanted = w->lists.used + w->lists.used / 8, step = w->memory_dwords + w->memory_dwords / 2;
	const uint64_t dwords = wanted > step ? wanted : step;
	if (w->memory_dwords >= w->most_dwords)
		return HX_FULL;
	w->memory_dwords = dwords < w->most_dwords ? dwords : w->most_dwords;
	xsdk_gpu_free(w->memory);
	w->memory = w->lists.memory = xsdk_gpu_alloc(w->memory_dwords * 4);
	w->lists.limit = w->memory ? w->memory_dwords : 0;
	w->grown++;
	xsdk_log_write("hevc_gpu: a picture's lists grow to %u KB%s", (unsigned)(w->memory_dwords >> 8), w->memory ? "" : ", which there isn't");
	return w->memory ? 0 : HX_NO_MEMORY;
}

int hevc_gpu_prepare(const HevcGpu *g, HevcGpuWork *w, const HevcGpuRecords *records)
{
	const HxRecords *const r = &records->lists;
	uint32_t frame_at[256], lowest = UINT32_MAX, end = 0;
	bool used[256] = { false };
	if (r->head.width != g->width || r->head.height != g->height || r->head.bits != g->bits || !g->frames[r->head.target])
		return HX_REFERENCE;
	for (HxWalk walk = { 0 }; hx_walk(&walk, r, HX_UNITS);)
		for (uint32_t i = walk.first; i < walk.end; i++)
			for (int list = 0; list < 2; list++)
				used[r->units[i].ref[list]] = true;
	for (int i = 0; i < HEVC_GPU_NUMBERS; i++)
		if (used[i] && g->frames[i] && address_of(g->frames[i]) < lowest)
			lowest = address_of(g->frames[i]);
	for (int i = 0; i < 256; i++) {
		// A float holds whole numbers up to 2^24, so what a picture is made from has to lie within 64 MB, which is also a stream's most.
		const uint32_t at = i < HEVC_GPU_NUMBERS && used[i] && g->frames[i] ? (address_of(g->frames[i]) - lowest) / 4 : UINT32_MAX;
		frame_at[i] = at == UINT32_MAX || at + g->frame_bytes / 4 > HEVC_GPU_REACH / 4 ? UINT32_MAX : at;
		if (frame_at[i] != UINT32_MAX && (frame_at[i] * 4 + g->frame_bytes) > end)
			end = frame_at[i] * 4 + g->frame_bytes;
	}
	// No further than they go: Xenia leaves draws out whose streams run past the memory's end.
	w->references = lowest;
	w->reference_bytes = end;
	int error;
	while ((error = hx_build(&w->lists, r, frame_at)) == HX_FULL)
		if ((error = grow_lists(w)))
			break;
	if (error)
		return error;
	if (r->head.flags & HEVC_HEAD_SAO) {
		const int side = 1 << r->head.log2_ctb, count = ((g->width + side - 1) / side) * ((g->height + side - 1) / side);
		for (int i = 0; i < count * 3; i++) {
			const HevcSao *const s = &r->saos[i / 3][i % 3];
			w->saos[2 * i] = (uint32_t)s->type << 24 | s->place << 16 | (uint8_t)s->offset[0] << 8 | (uint8_t)s->offset[1];
			w->saos[2 * i + 1] = (uint32_t)(uint8_t)s->offset[2] << 24 | (uint8_t)s->offset[3] << 16;
		}
	}
	__sync_synchronize();
	return 0;
}

static void set_picture_out(HevcGpu *g, const volatile uint32_t *memory)
{
	set_out_at(OUT, memory, SHORTS4, g->elements);
}

static bool draw_last(HevcGpu *g, bool add)
{
	bool good = true;
	for (int k = 0; k < HX_LAST; k++) {
		const int kind = HX_COLUMNS + (add ? HX_LAST : 0) + k;
		good = draw_run(g, SH_COLUMN16_1 + kind, &g->work->lists.residual[kind], k >= 5 && k < 12 ? 1 : 2, 1) && good;
	}
	return good;
}

static bool some(const HxRun *runs, int count)
{
	for (int i = 0; i < count; i++)
		if (runs[i].count)
			return true;
	return false;
}

static void set_rows(uint32_t pitch, uint32_t other)
{
	float c[5][4] = { { 0 } };
	for (int i = 0; i < 16; i++)
		c[i / 4][i % 4] = i * (pitch / 4);
	c[4][0] = other / 4;
	xsdk_gpu_set_vertex_constants(ROWS, c[0], 5);
}

static bool draw_motion(HevcGpu *g)
{
	const HxLists *const l = &g->work->lists;
	bool good = true;
	set_out_at(NARROW, g->picture, SHORTS2, g->elements * 2);
	set_stream(TAPS, g->taps, TAP_ROWS * 16);
	xsdk_gpu_set_vertices(REFERENCE, g->work->references, g->work->reference_bytes);
	set_stream(WEIGHTS, g->work->weights, HX_WEIGHT_ROWS * 32);
	for (int chroma = 0; chroma < 2; chroma++) {
		set_rows(chroma ? g->chroma_pitch : g->luma_pitch, g->cr_first - g->cb_first);
		for (int weighted = 0; weighted < 2; weighted++)
			for (int k = 0; k < HX_MOTION; k++) {
				const int kind = (2 * weighted + chroma) * HX_MOTION + k;
				good = draw_run(g, SH_LUMA0 + kind, &l->predict[kind], 4 + weighted, chroma || k >= 4 ? 2 : 1) && good;
			}
		for (int two = 0; two < 2; two++) {
			const int kind = HX_SMALL + 2 * chroma + two;
			good = draw_run(g, SH_LUMA0 + kind, &l->predict[kind], 5, chroma ? 2 : 1) && good;
		}
	}
	return good;
}

static bool draw_intra(HevcGpu *g)
{
	const HxLists *const l = &g->work->lists;
	bool good = true;
	set_stream(RESIDUAL, g->residual, g->elements * 8);
	set_stream(PICTURE, g->picture, g->elements * 8);
	for (int i = 0; i < l->levels; i++) {
		for (int k = 0; k < HX_INTRA; k++)
			good = draw_run(g, SH_I4_ANGULAR + k, &l->intra[i][k], 4, k >= 13 ? 2 : 1) && good;
		barrier(g, g->picture, g->elements * 8);
	}
	return good;
}

static bool draw_filter(HevcGpu *g)
{
	const uint32_t *const counts = g->records->lists.head.edges;
	uint32_t first[HEVC_EDGE_LISTS] = { 0 };
	bool good = true;
	for (int i = 1; i < HEVC_EDGE_LISTS; i++)
		first[i] = first[i - 1] + counts[i - 1];
	set_stream(PICTURE, g->picture, g->elements * 8);
	for (int down = 0; down < 2; down++) {
		const int luma = HEVC_LUMA_ACROSS + down, chroma = HEVC_CHROMA_ACROSS + down;
		if (!counts[luma] && !counts[chroma])
			continue;
		good = draw(g, SH_EDGE_LUMA_ACROSS + luma, g->records->edges + first[luma], 1, counts[luma], 1) && good;
		good = draw(g, SH_EDGE_LUMA_ACROSS + chroma, g->records->edges + first[chroma], 1, counts[chroma], 1) && good;
		barrier(g, g->picture, g->elements * 8);
	}
	return good;
}

static bool draw_place(HevcGpu *g)
{
	const HevcHead *const head = &g->records->lists.head;
	volatile uint32_t *const frame = g->frames[head->target];
	bool good = true;
	set_out_at(OUT, frame, SHORTS4, g->frame_bytes / 8);
	set_stream(OFFSETS, g->work->saos, g->work->sao_bytes);
	set_stream(PICTURE, g->picture, g->elements * 8);
	for (int c = 0; c < 2; c++) {
		const int side = 1 << head->log2_ctb;
		const float planes[4] = { (g->cr_first - g->cb_first) / 8, (c ? g->chroma_pitch : g->luma_pitch) / 8, (c ? g->cb_first : g->luma_first) / 8, 0 };
		const float extent[4] = { g->width >> c, g->height >> c, 8.0f / side, (g->width + side - 1) / side };
		xsdk_gpu_set_vertex_constants(PLANES, planes, 1);
		xsdk_gpu_set_vertex_constants(EXTENT, extent, 1);
		for (int k = 0; k < HX_PLACE / 2; k++)
			good = draw_run(g, SH_PLACE_LUMA + c * HX_PLACE / 2 + k, &g->work->lists.place[c * HX_PLACE / 2 + k], 1, 1) && good;
	}
	barrier(g, frame, g->frame_bytes);
	set_stream(PICTURE, frame, g->frame_bytes);
	good = draw(g, SH_BORDER, g->borders, 3, g->border_count, 1) && good;
	barrier(g, frame, g->frame_bytes);
	return good;
}

static bool draw_shown(HevcGpu *g)
{
	const HevcGpuShown *const s = &g->shown;
	bool good = true;
	set_out_at(OUT, g->show, BYTES4, s->bytes / 4);
	// The last blocks of a plane may reach a little past it.
	set_stream(PICTURE, g->frames[g->records->lists.head.target], g->frame_bytes + HEVC_GPU_BEYOND);
	for (int c = 0; c < 2; c++) {
		const float planes[4] = { (c ? g->chroma_pitch : g->luma_pitch) / 8, (c ? s->chroma_pitch : s->luma_pitch) / 4, 0, 0 };
		xsdk_gpu_set_vertex_constants(PLANES, planes, 1);
		good = draw(g, SH_SHOW, g->grid + (c ? 2 * g->grid_counts[0] : 0), 2, g->grid_counts[c], 1) && good;
	}
	barrier(g, g->show, s->bytes);
	return good;
}

static void set_constants(const HevcGpu *g)
{
	const int bits = g->bits;
	const float size[4] = { 16 * g->blocks, g->across, 8 * g->across, 16 * g->across };
	const float depth[2][4] = {
		{ (1 << bits) - 1, 1 << (bits - 8), 1.0f / (1 << (bits - 8)), 1 << (bits - 1) },
		{ 1 << (14 - bits), 1.0f / (1 << (20 - bits)), 1 << (20 - bits), 1.0f / (1 << (bits - 5)) },
	};
	const float over[4] = { 1.0f / (1 << (14 - bits)), 1.0f / (1 << (15 - bits)), 0, 0 };
	xsdk_gpu_set_vertex_constants(SIZE, size, 1);
	xsdk_gpu_set_vertex_constants(DEPTH, depth[0], 2);
	xsdk_gpu_set_vertex_constants(OVER, over, 1);
	xsdk_gpu_set_vertex_constants(SH_LITERALS, sh_literals[0], SH_LITERAL_COUNT);
}

bool hevc_gpu_draw(HevcGpu *g, HevcGpuWork *work, const HevcGpuRecords *records, int stages)
{
	const HxLists *const l = &work->lists;
	bool good = true;
	int clock = 0;
#define TIME() xsdk_gpu_write_clock(address_of(work->clocks + 4 * clock++), true)
	g->work = work;
	g->records = records;
	work->draws = work->barriers = 0;
	if (!g->drawn) {
		xsdk_gpu_invalidate(address_of(g->borders), g->border_count * 12);
		xsdk_gpu_invalidate(address_of(g->taps), TAP_ROWS * 16);
		xsdk_gpu_invalidate(address_of(g->grid), (g->grid_counts[0] + g->grid_counts[1]) * 8);
		g->drawn = true;
	}
	if (l->used)
		xsdk_gpu_invalidate(address_of(work->memory), l->used * 4);
	xsdk_gpu_invalidate(address_of(work->weights), l->weight_rows * 32);
	xsdk_gpu_invalidate(address_of(work->saos), work->sao_bytes);
	xsdk_gpu_invalidate(address_of(records->cells), records->cell_bytes);
	xsdk_gpu_invalidate(address_of(records->edges), records->edge_bytes);
	xsdk_gpu_set_target(1280, 720);
	// Nothing goes into eDRAM, where another part of the title may keep its own.
	XsdkBlendState nowhere;
	xsdk_gpu_blend_state(&nowhere, &(XsdkBlend){ .color_source = XSDK_BLEND_ONE, .alpha_source = XSDK_BLEND_ONE });
	xsdk_gpu_set_blend(&nowhere);
	set_constants(g);
	TIME();
	if (stages & HEVC_GPU_PREDICT) {
		set_picture_out(g, g->residual);
		set_stream(CELLS, records->cells, records->cell_bytes);
		if (some(l->residual, HX_COLUMNS)) {
			for (int k = 0; k < HX_COLUMNS; k++)
				good = draw_run(g, SH_COLUMN16_1 + k, &l->residual[k], 2, 1) && good;
			barrier(g, g->residual, g->elements * 8);
		}
		TIME();
		set_stream(RESIDUAL, g->residual, g->elements * 8);
		if (some(l->residual + HX_COLUMNS, HX_LAST)) {
			good = draw_last(g, false) && good;
			barrier(g, g->residual, g->elements * 8);
		}
		set_picture_out(g, g->picture);
		if (some(l->predict, HX_PREDICT)) {
			good = draw_motion(g) && good;
			barrier(g, g->picture, g->elements * 8);
		}
		TIME();
		if (some(l->residual + HX_COLUMNS + HX_LAST, HX_LAST)) {
			set_stream(CELLS, records->cells, records->cell_bytes);
			set_stream(RESIDUAL, g->residual, g->elements * 8);
			set_stream(PICTURE, g->picture, g->elements * 8);
			good = draw_last(g, true) && good;
			barrier(g, g->picture, g->elements * 8);
		}
	} else {
		TIME();
		TIME();
	}
	TIME();
	set_picture_out(g, g->picture);
	if (stages & HEVC_GPU_INTRA)
		good = draw_intra(g) && good;
	TIME();
	if (stages & HEVC_GPU_FILTER)
		good = draw_filter(g) && good;
	TIME();
	if (stages & HEVC_GPU_PLACE)
		good = draw_place(g) && good;
	if (stages & HEVC_GPU_PLACE && g->show)
		good = draw_shown(g) && good;
	TIME();
#undef TIME
	return good && !g->stopped;
}
