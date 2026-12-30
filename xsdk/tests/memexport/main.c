// Can a vertex shader write to memory here, and how fast? Decoding video on the GPU rests on it (xsdk/README.md). Each
// draw is a list of points off the screen whose vertices export 1 to 5 vectors to consecutive elements of a buffer: as
// four floats, each word its own index, and as four bytes. The CPU then checks every word and those beside the
// buffer. Then the time for a million vertices, by the GPU's clock.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <xsdk/gpu.h>
#include <xsdk/kernel.h>
#include <xsdk/log.h>
#include <xsdk/shader.h>

#include "shaders.h"

enum {
	POINTS = 60000,
	MOST = 5,
	GUARD_WORDS = 64,
	WORDS = POINTS * MOST * 4,
	BYTES = (WORDS + 2 * GUARD_WORDS) * 4,
	TIMED_DRAWS = 16,
	UNTOUCHED = 0xDEADBEEF,
	WIDTH = 1280,
	HEIGHT = 720,
	FORMAT_BYTES = 6,    // k_8_8_8_8
	FORMAT_FLOATS = 38,  // k_32_32_32_32_FLOAT
	NUMBER_UNSIGNED = 2,
	NUMBER_FLOAT = 7,
	SWAP_8IN32 = 2,
	PM4_WAIT_REG_MEM = 0x3C,
	PM4_EVENT_WRITE = 0x46,
	PM4_EVENT_WRITE_SHD = 0x58,
	CACHE_FLUSH_TS = 4,
	CACHE_FLUSH = 6,
	WAIT_UNTIL = 0x05C8,
	COHER_SIZE_HOST = 0x0A2F,
	COHER_BASE_HOST = 0x0A30,
	COHER_STATUS_HOST = 0x0A31,
	COHER_ACTIONS = 0x03000100,
	WAIT_EQUAL = 3,
	WAIT_INTERVAL = 8,
	WAIT_3D_IDLE_CLEAN = 1 << 17,
};

static XsdkShader vertex[MOST + 1][2], pixel;  // by vectors, and by how much the shader allocates
static volatile uint32_t *memory, *clocks;
static int checks, failures;

static uint32_t bits(float value)
{
	uint32_t word;
	memcpy(&word, &value, sizeof(word));
	return word;
}

static void check(bool good, const char *what, int vectors, const char *format)
{
	checks++;
	failures += !good;
	xsdk_log_write("%s: %s, %d vectors a vertex, %s", good ? "PASS" : "FAIL", what, vectors, format);
}

// The state for draws that write from memory's word GUARD_WORDS on.
// step: how many elements a vertex goes on by.
static void set_up(int vectors, int step, bool wide, bool floats)
{
	const uint32_t address = xsdk_gpu_address(memory + GUARD_WORDS);
	const uint32_t format = floats ? FORMAT_FLOATS : FORMAT_BYTES, number = floats ? NUMBER_FLOAT : NUMBER_UNSIGNED;
	const uint32_t stream[4] = { 0x40000000 | address >> 2, 0x4B000000, 0x4B000000 | number << 16 | format << 8 | SWAP_8IN32,
		0x4B000000 | (uint32_t)(POINTS * step) };
	float constants[8 + MOST][4] = { { 0 } };
	memcpy(constants[0], stream, sizeof(stream));
	constants[1][1] = step;
	for (int c = 0; c < 4; c++) {
		constants[2][c] = floats ? 4 * step : 0;
		for (int v = 0; v < MOST; v++)
			constants[8 + v][c] = floats ? 4 * v + c : 10 * (c + 1) + v;
	}
	constants[3][0] = constants[3][1] = -8;
	constants[3][3] = 1;
	xsdk_gpu_set_target(WIDTH, HEIGHT);
	xsdk_gpu_set_shaders(&vertex[vectors][wide], &pixel);
	xsdk_gpu_set_vertex_constants(0, constants[0], 8 + MOST);
}

static uint32_t wanted(int word, int vectors, int step, bool floats)
{
	const int v = (floats ? word / 4 : word) % step;
	return v >= vectors ? UNTOUCHED : floats ? bits(word) : (uint32_t)(40 + v) << 24 | (30 + v) << 16 | (20 + v) << 8 | (10 + v);
}

static int count_wrong(int vectors, int step, bool floats, bool log)
{
	const int words = POINTS * step * (floats ? 4 : 1);
	int wrong = 0, untouched = 0, beside = 0;
	for (int i = 0; i < words; i++) {
		const uint32_t held = memory[GUARD_WORDS + i];
		if (held == wanted(i, vectors, step, floats))
			continue;
		untouched += held == UNTOUCHED;
		if (wrong++ < 4 && log)
			xsdk_log_write("  word %d: %08X, wanted %08X", i, (unsigned)held, (unsigned)wanted(i, vectors, step, floats));
	}
	for (int i = 0; i < GUARD_WORDS; i++)
		beside += (memory[i] != UNTOUCHED) + (memory[GUARD_WORDS + words + i] != UNTOUCHED);
	if (log && (wrong || beside))
		xsdk_log_write("  %d of %d words wrong, %d of them untouched; %d written beside", wrong, words, untouched, beside);
	return wrong + beside;
}

// The export's last lines stay in the GPU's cache until something flushes it: a fence alone doesn't. This is what a
// resolve does (xsdk:src/gpu_resolve.c): the flush event, a wait for memory to be coherent, then for the GPU to idle.
static void flush(void)
{
#ifdef HANG
	// The event that flushes and then writes a word hangs the console's GPU; Xenia carries on.
	volatile uint32_t *const packet = xsdk_gpu_reserve(4);
	packet[0] = xsdk_gpu_type3(PM4_EVENT_WRITE_SHD, 3);
	packet[1] = CACHE_FLUSH_TS;
	packet[2] = xsdk_gpu_address(clocks + 8) | SWAP_8IN32;
	packet[3] = 1;
#else
	static const uint32_t COHER_BUSY = 0x80000000;
	const uint32_t address = xsdk_gpu_address(memory) & ~4095u;
	const uint32_t words[] = {
		xsdk_gpu_type3(PM4_EVENT_WRITE, 1), CACHE_FLUSH,
		COHER_STATUS_HOST, COHER_ACTIONS,
		COHER_SIZE_HOST, (BYTES + 2 * 4095) & ~4095u,
		COHER_BASE_HOST, address,
		xsdk_gpu_type3(PM4_WAIT_REG_MEM, 5), WAIT_EQUAL, COHER_STATUS_HOST, 0, COHER_BUSY, WAIT_INTERVAL,
		WAIT_UNTIL, WAIT_3D_IDLE_CLEAN,
	};
	const int count = sizeof(words) / sizeof(words[0]);
	volatile uint32_t *const packets = xsdk_gpu_reserve(count);
	for (int i = 0; i < count; i++)
		packets[i] = words[i];
#endif
}

static bool finish(void)
{
	return NT_SUCCESS(xsdk_gpu_wait(xsdk_gpu_fence(), 3000));
}

static bool test(int vectors, int step, bool wide, bool floats)
{
	char name[64];
	snprintf(name, sizeof(name), "%s, a step of %d%s", floats ? "floats" : "bytes", step, wide ? ", allocating 2" : "");
	for (int i = 0; i < BYTES / 4; i++)
		memory[i] = UNTOUCHED;
	set_up(vectors, step, wide, floats);
	xsdk_gpu_draw(XSDK_PRIMITIVE_POINT_LIST, POINTS);
	const bool landed = finish();
	const int at_fence = count_wrong(vectors, step, floats, false);
	flush();
	if (!landed || !finish()) {
		check(false, "the draw finishes", vectors, name);
		return false;
	}
	// The shader's alloc gives how many groups of 4 elements a vertex writes in. In more groups than that, the console
	// loses or misplaces elements, where Xenia writes them all; so that's only reported.
	const bool too_few = !wide && (vectors > 4 || (vectors > 1 && step % 4 && step != 2));
	const int wrong = count_wrong(vectors, step, floats, !too_few);
	if (too_few)
		xsdk_log_write("%d vectors a vertex, %s, in more groups than allocated: %d words wrong", vectors, name, wrong);
	else
		check(!wrong, "every word", vectors, name);
	if (at_fence > wrong)
		xsdk_log_write("  %d more were wrong before the flush", at_fence - wrong);

	xsdk_gpu_write_clock(xsdk_gpu_address(clocks), true);
	for (int i = 0; i < TIMED_DRAWS; i++)
		xsdk_gpu_draw(XSDK_PRIMITIVE_POINT_LIST, POINTS);
	flush();
	xsdk_gpu_write_clock(xsdk_gpu_address(clocks + 4), true);
	if (!finish())
		return false;
	const double us = (xsdk_gpu_clock_value(clocks + 4) - xsdk_gpu_clock_value(clocks)) / 498.75;
	const double vertices = (double)TIMED_DRAWS * POINTS, size = vertices * vectors * (floats ? 16 : 4);
	xsdk_log_write("| %d | %s | %.0f million vertices/s | %.0f MB/s |", vectors, name, vertices / us, size / us);
	return true;
}

int main(void)
{
	static const struct { int vectors; bool wide; const uint32_t *words; uint32_t bytes; } sources[] = {
		{ 1, false, export_1, sizeof(export_1) }, { 2, false, export_2, sizeof(export_2) },
		{ 3, false, export_3, sizeof(export_3) }, { 4, false, export_4, sizeof(export_4) },
		{ 5, false, export_5, sizeof(export_5) }, { 3, true, export_3_wide, sizeof(export_3_wide) },
		{ 5, true, export_5_wide, sizeof(export_5_wide) },
	};
	static const struct { int vectors, step; bool wide; } tests[] = { { 1, 1, false }, { 2, 2, false }, { 3, 4, false },
		{ 4, 4, false }, { 3, 3, false }, { 3, 3, true }, { 5, 5, false }, { 5, 5, true } };
	if (!NT_SUCCESS(xsdk_gpu_open())) {
		xsdk_log_write("FAIL: the GPU doesn't open");
		return 1;
	}
	memory = xsdk_gpu_alloc(BYTES);
	clocks = xsdk_gpu_alloc(64);
	bool good = memory && clocks && NT_SUCCESS(xsdk_shader_load(&pixel, triangle_pixel, sizeof(triangle_pixel)));
	for (int i = 0; i < (int)(sizeof(sources) / sizeof(sources[0])); i++)
		good = good && NT_SUCCESS(xsdk_shader_load(&vertex[sources[i].vectors][sources[i].wide], sources[i].words,
			sources[i].bytes));
	if (!good)
		xsdk_log_write("FAIL: memory or shaders");
	for (int floats = 1; floats >= 0; floats--)
		for (int i = 0; good && i < (int)(sizeof(tests) / sizeof(tests[0])); i++)
			good = test(tests[i].vectors, tests[i].step, tests[i].wide, floats);
	xsdk_log_write("memexport: %d checks, %d failures%s", checks, failures, good ? "" : ", stopped early");
	(void)xsdk_gpu_close();
	return failures != 0 || !good;
}
