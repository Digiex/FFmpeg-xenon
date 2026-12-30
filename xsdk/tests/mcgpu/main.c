// H.264's luma motion compensation on the graphics chip: vertex shaders (gen_shaders.py) that write a 1080p frame to
// memory, against FFmpeg's own functions, to the bit, and timed. Part of finding out what decoding there would take
// (xsdk/README.md, "Decoding on the graphics chip"). No stream is decoded: the vectors are random.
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

#include "libavcodec/h264qpel.h"

#include "mc.h"
#include "scene.h"

enum {
	CLOCK_WORDS = 4,
};

static McGpu gpu;
static H264QpelContext qpel;
static uint8_t *source, *middle, *expected;  // the CPU's copies, in cached memory
static McBlock *blocks;
static int checks, failures;
static uint32_t state = MC_SEED;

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

static void on_cpu(uint8_t *to, const uint8_t *from, int count, int size)
{
	const int table = size == 16 ? 0 : size == 8 ? 1 : 2;
	for (int i = 0; i < count; i++) {
		const McBlock *const b = &blocks[i];
		qpel.put_h264_qpel_pixels_tab[table][b->fraction](to + mc_offset(b->x, b->y), from + mc_offset(b->sx, b->sy), MC_PITCH);
	}
}

static bool same(int frame, const uint8_t *wanted, const char *what)
{
	int wrong = 0;
	for (int y = 0; y < MC_HEIGHT; y++) {
		static uint32_t row[MC_WIDTH / 4];
		volatile const uint32_t *const held = gpu.frames[frame] + mc_offset(0, y) / 4;
		for (int i = 0; i < MC_WIDTH / 4; i++)
			row[i] = held[i];
		if (!memcmp(row, wanted + mc_offset(0, y), MC_WIDTH))
			continue;
		for (int x = 0; x < MC_WIDTH; x++)
			if (((uint8_t *)row)[x] != wanted[mc_offset(x, y)] && wrong++ < 3)
				xsdk_log_write("  (%d, %d): %d, wanted %d", x, y, ((uint8_t *)row)[x], wanted[mc_offset(x, y)]);
	}
	if (wrong)
		xsdk_log_write("  %d of %d pixels wrong", wrong, MC_WIDTH * MC_HEIGHT);
	check(!wrong, what);
	return !wrong;
}

static bool wait(void)
{
	const bool landed = NT_SUCCESS(xsdk_gpu_wait(xsdk_gpu_fence(), 40000));
	if (!landed)
		check(false, "the GPU finishes");
	return landed;
}

static bool run(int size, int fraction, const char *name)
{
	char what[96];
	const int count = mc_make_blocks(blocks, size, fraction, 8, &state);
	double start = now_ms();
	on_cpu(expected, source, count, size);
	const double cpu_ms = now_ms() - start;
	mc_clear(&gpu, 1);
	start = now_ms();
	mc_prepare(&gpu, blocks, count, size);
	const double prepare_ms = now_ms() - start;
	xsdk_gpu_set_target(1280, 720);
	xsdk_gpu_write_clock(xsdk_gpu_address(gpu.clocks), true);
	start = now_ms();
	mc_draw(&gpu, 0, 1);
	const double draw_ms = now_ms() - start;
	xsdk_gpu_write_clock(xsdk_gpu_address(gpu.clocks + CLOCK_WORDS), true);
	if (!wait())
		return false;
	const double gpu_ms = (xsdk_gpu_clock_value(gpu.clocks + CLOCK_WORDS) - xsdk_gpu_clock_value(gpu.clocks)) / 498750.0;
	snprintf(what, sizeof(what), "%dx%d, %s", size, size, name);
	same(1, expected, what);
	xsdk_log_write("| %s | GPU %.2f ms | CPU: lists %.2f, draws %.2f ms | FFmpeg on one thread %.2f ms |", what, gpu_ms,
		prepare_ms, draw_ms, cpu_ms);
	return true;
}

// A frame predicted from one the GPU has just written, in one submission.
static bool run_chain(void)
{
	const int count = mc_make_blocks(blocks, 16, -1, 8, &state);
	on_cpu(middle, source, count, 16);
	mc_clear(&gpu, 1);
	mc_clear(&gpu, 2);
	mc_prepare(&gpu, blocks, count, 16);
	xsdk_gpu_set_target(1280, 720);
	mc_draw(&gpu, 0, 1);
	if (!wait())  // the second list goes where the first was
		return false;
	mc_clear(&gpu, 1);
	mc_draw(&gpu, 0, 1);
	const int first = gpu.used;
	const int again = mc_make_blocks(blocks, 8, -1, MC_PAD + 8, &state);
	on_cpu(expected, middle, again, 8);
	mc_prepare_after(&gpu, blocks, again, 8, first);
	mc_draw(&gpu, 1, 2);
	return wait() && same(2, expected, "8x8 from a frame written just before, in one submission");
}

int main(void)
{
	static const char *const names[] = { "whole pixels", "half across (b)", "half both ways (j)", "a quarter and a half (i)",
		"quarters both ways (e)" };
	static const int fractions[] = { 0, 2, 10, 9, 5 };
	ff_h264qpel_init(&qpel, 8);
	source = memalign(128, MC_BYTES);
	middle = memalign(128, MC_BYTES);
	expected = memalign(128, MC_BYTES);
	blocks = malloc(MC_WIDTH * MC_HEIGHT / 16 * sizeof(*blocks));
	if (!source || !middle || !expected || !blocks || !NT_SUCCESS(xsdk_gpu_open()) || !mc_open(&gpu)) {
		xsdk_log_write("FAIL: the GPU, memory or the shaders");
		return 1;
	}
	mc_make_source(source, &state);
	memcpy(middle, source, MC_BYTES);
	mc_load(&gpu, 0, source);

	bool alive = run(16, -1, "any vector");
	xsdk_log_write("mcgpu: checksum %08X, of the frame ui_hook.c predicts", (unsigned)mc_checksum((uint32_t *)expected));
	alive = alive && run(8, -1, "any vector") && run(4, -1, "any vector");
	for (int i = 0; alive && i < 5; i++)
		alive = run(16, fractions[i], names[i]);
	alive = alive && run_chain();
	xsdk_log_write("mcgpu: %d checks, %d failures%s", checks, failures, alive ? "" : ", stopped early");
	(void)xsdk_gpu_close();
	return failures != 0 || !alive;
}
