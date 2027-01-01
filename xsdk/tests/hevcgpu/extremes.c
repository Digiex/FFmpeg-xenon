// The inverse transforms at the ends of what a coefficient can be, which no encoder writes: random blocks of -32768, 32767
// and what is between, through hevc_gpu.c over pc/, against rebuild.c: what intra prediction is to add, and what is added to a picture.
// Part of the console's test, and with EXTREMES_MAIN a program over pc/. usage: extremes <rounds>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../gpu/hevc_gpu.h"
#include "rebuild.h"
#include <xsdk/gpu.h>
#ifdef EXTREMES_MAIN
#define SAY printf
#else
#include <xsdk/log.h>
#define SAY xsdk_log_write
#define pc_pending() 0
static const struct { int faults; } pc_gpu;
#endif

int extremes(int rounds, int *blocks, void (*ran)(const HevcGpu *gpu));

enum { WIDTH = 256, HEIGHT = 128, MOST = 4096 };

static HevcGpu gpu;
static HevcGpuWork work;
static HevcGpuRecords records;
static HevcTransform transforms[MOST];
static HevcCell cells[WIDTH * HEIGHT / 8];
static HevcSao saos[WIDTH * HEIGHT / 256][3];
static int16_t *wanted[3];
static uint16_t *added[3];
static uint32_t state = 1;

static uint32_t next(void)
{
	state ^= state << 13;
	state ^= state >> 17;
	return state ^= state << 5;
}

static void keep(int stage, const HevcPlanes *now, int16_t *const *residual)
{
	for (int c = 0; c < 3 && stage == HEVC_AFTER_MOTION; c++) {
		memcpy(wanted[c], residual[c], 2 * (now->width >> !!c) * (now->height >> !!c));
		memcpy(added[c], now->plane[c], 2 * (now->width >> !!c) * (now->height >> !!c));
	}
}

static int16_t level(int kind)
{
	const uint32_t v = next();
	switch (kind) {
	case 0: return v & 1 ? 32767 : -32768;
	case 1: return v & 1 ? 32767 : 32766;
	case 2: return -32768;
	case 3: return (int16_t)(v >> 8);
	default: return v & 7 ? 0 : (int)(v >> 8 & 63) - 32;
	}
}

int extremes(int rounds, int *blocks, void (*ran)(const HevcGpu *gpu))
{
	int wrong = 0;
	*blocks = 0;
	HevcPlanes out;
	hevc_planes_open(&out, WIDTH, HEIGHT);
	for (int c = 0; c < 3; c++) {
		wanted[c] = malloc(2 * WIDTH * HEIGHT);
		added[c] = malloc(2 * WIDTH * HEIGHT);
	}
	hevc_rebuild_after = keep;
	records.cells = xsdk_gpu_alloc(sizeof(cells));
	records.edges = xsdk_gpu_alloc(4);
	for (int round = 0; round < rounds; round++) {
		const int bits = 8 + 2 * (round % 3), kind = round / 3 % 5, add = round / 15 % 2;
		uint32_t count = 0, cell = 0;
		if (!hevc_gpu_open(&gpu, WIDTH, HEIGHT, bits) || !hevc_gpu_open_work(&gpu, &work, gpu.blocks * 54, gpu.blocks * 54))
			return 2;
		gpu.frames[0] = xsdk_gpu_alloc(gpu.frame_bytes);
		for (int c = 0; c < 3; c++)
			for (int y = 0; y < HEIGHT >> !!c; y += 32)
				for (int x = 0; x < WIDTH >> !!c; x += 32) {
					const int log2 = 2 + next() % 4, size = 1 << log2;
					for (int j = 0; j < 32; j += size)
						for (int i = 0; i < 32; i += size) {
							HevcTransform *const t = &transforms[count];
							const int columns = log2 < 4 ? log2 - 1 : 1 << next() % (log2 - 1), way = log2 == 2 ? next() % 3 : 0;
							if (y + j >= HEIGHT >> !!c || x + i >= WIDTH >> !!c)
								continue;
							count++;
							*t = (HevcTransform){ HEVC_WHERE(x + i, y + j, log2) | c << 22 | way << 24 | (add ? 0 : HEVC_OF_INTRA), cell, 0 };
							if (log2 > 2 && next() % 8 == 0) {
								t->where |= HEVC_DC_ONLY;
								t->cell = level(kind);
								continue;
							}
							for (int k = 0; k < columns; k++) {
								const int rows = log2 < 4 ? columns : 1 << next() % (log2 - 1);
								t->rows |= (uint32_t)rows << 4 * k;
								for (int r = 0; r < rows * 16; r++)
									cells[cell + r / 16].v[r % 16] = level(kind);
								cell += rows;
							}
						}
				}
		records.lists = (HxRecords){ { .width = WIDTH, .height = HEIGHT, .bits = bits, .log2_ctb = 4 }, NULL, (const HevcSao (*)[3])saos, NULL, transforms, NULL,
			0, count, 0 };
		for (uint32_t i = 0; i < cell * 8; i++) {
			const int16_t *const v = &cells[i / 8].v[2 * (i % 8)];
			records.cells[i] = (uint32_t)(uint16_t)v[0] << 16 | (uint16_t)v[1];
		}
		records.cell_bytes = cell * 32;
		const HevcPicture in = { &records.lists.head, NULL, records.lists.saos, NULL, NULL, transforms, cells, NULL, 0, count, 0 };
		(void)hevc_rebuild(&in, &out, NULL);
		// What rebuild.c has where nothing is predicted.
		for (uint32_t i = 0; i < gpu.elements * 2; i++)
			gpu.picture[i] = 0x02AA02AA;
		xsdk_gpu_invalidate(xsdk_gpu_address(gpu.picture), gpu.elements * 8);
		if (hevc_gpu_prepare(&gpu, &work, &records) || !hevc_gpu_draw(&gpu, &work, &records, HEVC_GPU_PREDICT)
			|| xsdk_gpu_wait(xsdk_gpu_fence(), 600000) || pc_pending() || pc_gpu.faults)
			wrong++;
		for (int c = 0; c < 3; c++)
			for (int y = 0; y < HEIGHT >> !!c; y++)
				for (int x = 0; x < WIDTH >> !!c; x++) {
					const uint32_t at = ((hx_cell(&work.lists, c, x / 4, y / 4) & 0xFFFFFF) + y % 4) * 4 + x % 4;
					const int16_t got = (add ? gpu.picture : gpu.residual)[at / 2] >> (at & 1 ? 0 : 16);
					const int want = add ? added[c][y * (WIDTH >> !!c) + x] : wanted[c][y * (WIDTH >> !!c) + x];
					if (got != want && wrong++ < 6)
						SAY("  round %d, %d bits, plane %d, %d,%d: %d, not %d\n", round, bits, c, x, y, got, want);
				}
		*blocks += count;
		if (ran)
			ran(&gpu);
		hevc_gpu_close_work(&work);
		xsdk_gpu_free(gpu.frames[0]);
		hevc_gpu_close(&gpu);
	}
	hevc_rebuild_after = NULL;
	xsdk_gpu_free(records.cells);
	xsdk_gpu_free(records.edges);
	hevc_planes_close(&out);
	for (int c = 0; c < 3; c++) {
		free(wanted[c]);
		free(added[c]);
	}
	return wrong;
}

#ifdef EXTREMES_MAIN
int main(int argc, char **argv)
{
	const int rounds = argc > 1 ? atoi(argv[1]) : 60;
	int blocks;
	const int wrong = extremes(rounds, &blocks, NULL);
	printf("%s: extremes: %d rounds, %d blocks, %d samples wrong\n", wrong ? "FAIL" : "PASS", rounds, blocks, wrong);
	return wrong != 0;
}
#endif
