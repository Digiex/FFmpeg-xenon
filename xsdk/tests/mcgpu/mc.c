#include "mc.h"

#include <string.h>

#include <xsdk/gpu.h>
#include <xsdk/kernel.h>

#include "shaders.h"

enum {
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
	PITCH_WORDS = MC_PITCH / 4,
};

bool mc_open(McGpu *gpu)
{
	bool good = NT_SUCCESS(xsdk_shader_load(&gpu->pixel, mc_pixel, sizeof(mc_pixel)));
	for (int i = 0; i < MC_BINS; i++)
		good = good && NT_SUCCESS(xsdk_shader_load(&gpu->shaders[i], mc_shaders[i / 4][i % 4].words, mc_shaders[i / 4][i % 4].bytes));
	for (int i = 0; i < MC_FRAMES; i++)
		good = good && (gpu->frames[i] = xsdk_gpu_alloc(MC_BYTES));
	return good && (gpu->records = (volatile float *)xsdk_gpu_alloc(MC_RECORDS * 8)) && (gpu->clocks = xsdk_gpu_alloc(64));
}

void mc_load(McGpu *gpu, int frame, const uint8_t *pixels)
{
	for (int i = 0; i < MC_BYTES / 4; i++)
		gpu->frames[frame][i] = ((const uint32_t *)pixels)[i];
	xsdk_gpu_invalidate(xsdk_gpu_address(gpu->frames[frame]), MC_BYTES);
}

void mc_clear(McGpu *gpu, int frame)
{
	for (int i = 0; i < MC_BYTES / 4; i++)
		gpu->frames[frame][i] = 0x5A5A5A5A;
}

void mc_prepare_after(McGpu *gpu, const McBlock *blocks, int count, int size, int first)
{
	int next[MC_BINS];
	memset(gpu->count, 0, sizeof(gpu->count));
	for (int i = 0; i < count; i++)
		gpu->count[blocks[i].fraction << 2 | ((blocks[i].sx - 2) & 3)]++;
	for (int i = 0, at = first; i < MC_BINS; i++) {
		gpu->first[i] = next[i] = at;
		at += gpu->count[i];
	}
	for (int i = 0; i < count; i++) {
		const McBlock *const b = &blocks[i];
		volatile float *const record = gpu->records + 2 * next[b->fraction << 2 | ((b->sx - 2) & 3)]++;
		record[0] = (b->sy - 2 + MC_PAD) * PITCH_WORDS + ((b->sx - 2 + MC_PAD) >> 2);
		record[1] = (b->y + MC_PAD) * PITCH_WORDS + ((b->x + MC_PAD) >> 2);
	}
	gpu->size = size;
	gpu->used = first + count;
	xsdk_gpu_invalidate(xsdk_gpu_address((volatile uint32_t *)gpu->records) + first * 8, count * 8);
}

void mc_prepare(McGpu *gpu, const McBlock *blocks, int count, int size)
{
	mc_prepare_after(gpu, blocks, count, size, 0);
}

static void flush(uint32_t address)
{
	const uint32_t words[] = {
		xsdk_gpu_type3(PM4_EVENT_WRITE, 1), CACHE_FLUSH,
		COHER_STATUS_HOST, COHER_ACTIONS,
		COHER_SIZE_HOST, (MC_BYTES + 2 * (PAGE - 1)) & ~(PAGE - 1),
		COHER_BASE_HOST, address & ~(uint32_t)(PAGE - 1),
		xsdk_gpu_type3(PM4_WAIT_REG_MEM, 5), WAIT_EQUAL, COHER_STATUS_HOST, 0, 0x80000000, WAIT_INTERVAL,
		WAIT_UNTIL, WAIT_3D_IDLE_CLEAN,
	};
	volatile uint32_t *const packets = xsdk_gpu_reserve(sizeof(words) / 4);
	for (unsigned i = 0; i < sizeof(words) / 4; i++)
		packets[i] = words[i];
	// What the vertex cache holds of the frame from before.
	xsdk_gpu_invalidate(address, MC_BYTES);
}

void mc_draw(McGpu *gpu, int from, int to)
{
	const uint32_t target = xsdk_gpu_address(gpu->frames[to]);
	const int across = gpu->size / 4, points = across * across;
	union { uint32_t words[4]; float floats[4]; } stream = { { 0x40000000 | target >> 2, 0x4B000000,
		0x4B000000 | 2 << 16 | 6 << 8 | 2, 0x4B000000 | MC_BYTES / 4 } };
	float c[MC_WEIGHTS + 24][4] = {
		[4] = { 1.0f / points, points, 1.0f / across, across },
		[5] = { 0, 1, 4 * PITCH_WORDS, 0 },
		[9] = { -5, 20, 1 / 32.0f, 1 / 1024.0f },
		[10] = { 0, 255, 0.5f, 0 },
		[11] = { -8, -8, 0, 1 },
	};
	for (int row = 0; row < 4; row++) {
		memcpy(c[row], stream.floats, sizeof(c[row]));
		c[row][1] += row * PITCH_WORDS;  // a whole number of elements: the exponent leaves the low 23 bits for it
	}
	for (int row = 0; row < 12; row++)
		c[6 + row / 4][row % 4] = row * PITCH_WORDS;
	memcpy(c[MC_WEIGHTS], mc_weights, sizeof(mc_weights));
	xsdk_gpu_set_vertex_constants(0, c[0], MC_WEIGHTS + 24);
	xsdk_gpu_set_vertices(1, xsdk_gpu_address(gpu->frames[from]), MC_BYTES);
	for (int i = 0; i < MC_BINS; i++) {
		if (!gpu->count[i])
			continue;
		xsdk_gpu_set_shaders(&gpu->shaders[i], &gpu->pixel);
		xsdk_gpu_set_vertices(0, xsdk_gpu_address((volatile uint32_t *)gpu->records) + gpu->first[i] * 8, gpu->count[i] * 8);
		xsdk_gpu_draw(XSDK_PRIMITIVE_POINT_LIST, gpu->count[i] * points);
	}
	flush(target);
}
