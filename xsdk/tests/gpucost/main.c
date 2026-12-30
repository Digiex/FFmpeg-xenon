// What a vertex shader that computes costs on the GPU, by its instructions, reads, writes and registers, and what a draw and
// a flush cost. Each shader runs over the same number of points, a few times; the quickest counts.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <xsdk/gpu.h>
#include <xsdk/kernel.h>
#include <xsdk/log.h>
#include <xsdk/shader.h>

#include "cost_shaders.h"

enum {
	PM4_WAIT_REG_MEM = 0x3C,
	PM4_EVENT_WRITE = 0x46,
	CACHE_FLUSH = 6,
	WAIT_UNTIL = 0x05C8,
	SQ_GPR_MANAGEMENT = 0x0D00,
	WAIT_3D_IDLE_CLEAN = 1 << 17,
	BYTES4 = 2 << 16 | 6 << 8,
	SWAP_WORDS = 2,
	POINTS = 32768,
	TIMES = 4,
	READ_WORDS = 1 << 18,
	WRITE_BYTES = POINTS * 8 * 16,
	OWN_SPLIT = 64,
};

static XsdkShader shaders[SH_COUNT], pixel;
static volatile uint32_t *from, *to, *clocks;
static int split = OWN_SPLIT;

static void put(const uint32_t *words, unsigned count)
{
	volatile uint32_t *const packets = xsdk_gpu_reserve(count);
	for (unsigned i = 0; i < count; i++)
		packets[i] = words[i];
}

static void flush(void)
{
	const uint32_t address = xsdk_gpu_address(to);
	const uint32_t words[] = { WAIT_UNTIL, WAIT_3D_IDLE_CLEAN, xsdk_gpu_type3(PM4_EVENT_WRITE, 1), CACHE_FLUSH, 0x0A31, 0x03000100,
		0x0A2F, WRITE_BYTES, 0x0A30, address, xsdk_gpu_type3(PM4_WAIT_REG_MEM, 5), 3, 0x0A31, 0, 0x80000000, 8, WAIT_UNTIL,
		WAIT_3D_IDLE_CLEAN };
	put(words, sizeof(words) / 4);
	xsdk_gpu_invalidate(address, WRITE_BYTES);
}

// The vertex shaders' share of the 128 registers; at once, or as xsdk's set-up does it.
static void set_split(int wanted, bool stepped)
{
	if (!stepped) {
		const uint32_t words[] = { WAIT_UNTIL, WAIT_3D_IDLE_CLEAN, SQ_GPR_MANAGEMENT, (uint32_t)wanted << 12 | (128 - wanted) << 4 };
		put(words, 4);
		split = wanted;
		return;
	}
	while (split != wanted) {
		split += wanted > split ? 1 : -1;
		const uint32_t v = (uint32_t)split << 12 | (128 - split) << 4;
		const uint32_t words[] = { WAIT_UNTIL, WAIT_3D_IDLE_CLEAN, 7 << 16 | 1 << 15 | SQ_GPR_MANAGEMENT, v | 1, v | 1, v | 1, v | 1,
			v | 1, v | 1, v | 1, v | 1, SQ_GPR_MANAGEMENT, v };
		put(words, sizeof(words) / 4);
	}
}

static void begin(void)
{
	const union { uint32_t words[4]; float floats[4]; } stream = { { 0x40000000 | xsdk_gpu_address(to) >> 2, 0x4B000000,
		0x4B000000 | BYTES4 | SWAP_WORDS, 0x4B000000 | WRITE_BYTES / 4 } };
	xsdk_gpu_set_target(1280, 720);
	xsdk_gpu_set_vertex_constants(0, stream.floats, 1);
	xsdk_gpu_set_vertex_constants(SH_LITERALS, sh_literals[0], SH_LITERAL_COUNT);
	xsdk_gpu_set_vertices(1, xsdk_gpu_address(from), READ_WORDS * 4);
}

// The quickest of a few runs in ns, with the points in so many draws and a flush after each or after the last.
static double run(int shader, int points, int draws, bool flushes)
{
	begin();
	for (int t = 0; t < TIMES; t++) {
		xsdk_gpu_set_shaders(&shaders[shader], &pixel);
		flush();
		xsdk_gpu_write_clock(xsdk_gpu_address(clocks + 8 * t), true);
		for (int d = 0; d < draws; d++) {
			xsdk_gpu_draw(XSDK_PRIMITIVE_POINT_LIST, points / draws);
			if (flushes)
				flush();
		}
		if (!flushes)
			flush();
		xsdk_gpu_write_clock(xsdk_gpu_address(clocks + 8 * t + 4), true);
	}
	if (!NT_SUCCESS(xsdk_gpu_wait(xsdk_gpu_fence(), 60000))) {
		xsdk_log_write("FAIL: the GPU doesn't finish");
		exit(1);
	}
	double best = 1e30;
	for (int t = 0; t < TIMES; t++) {
		const double ns = (xsdk_gpu_clock_value(clocks + 8 * t + 4) - xsdk_gpu_clock_value(clocks + 8 * t)) / 0.49875;
		best = ns < best ? ns : best;
	}
	return best;
}

static uint32_t sum_of(int shader)
{
	uint32_t sum = 0;
	for (int i = 0; i < POINTS * 4 * sh_code[shader].writes; i++)
		sum = (sum << 5 | sum >> 27) ^ to[i];
	return sum;
}

// Whether mini fetches bring what full ones do, by how they are encoded: the dwords they brought, by number.
static void encodings(void)
{
	for (int i = 0; i < READ_WORDS; i++)
		from[i] = i;
	__asm__ volatile("sync" ::: "memory");
	xsdk_gpu_invalidate(xsdk_gpu_address(from), READ_WORDS * 4);
	for (int s = 0; s < ENCODINGS; s++) {
		for (int i = 0; i < 4096 * 8; i++)
			to[i] = 0xEEEEEEEE;
		__asm__ volatile("sync" ::: "memory");
		const double ns = run(s, 4096, 1, false) / 4096;
		int wrong = 0;
		for (int i = 0; i < 4096 * 8; i++)
			wrong += to[i] != (uint32_t)i;
		xsdk_log_write("%s: %s, %d wrong, %.2f ns a vertex", wrong ? "FAIL" : "PASS", sh_code[s].name, wrong, ns);
		if (wrong)
			for (int v = 0; v < 260; v += v < 2 ? 1 : 129)
				xsdk_log_write("  vertex %d: %x %x %x %x %x %x %x %x", v, to[v * 8], to[v * 8 + 1], to[v * 8 + 2], to[v * 8 + 3], to[v * 8 + 4],
					to[v * 8 + 5], to[v * 8 + 6], to[v * 8 + 7]);
	}
}

int main(void)
{
	static const struct { int registers; bool stepped; } splits[] = { { 64, false }, { 112, false }, { 64, false }, { 112, true }, { 64, true }, { 32, true } };
	double times[sizeof(splits) / sizeof(splits[0])][SH_COUNT] = { 0 };
	int failures = 0;
	if (!NT_SUCCESS(xsdk_gpu_open()) || !(from = xsdk_gpu_alloc(READ_WORDS * 4)) || !(to = xsdk_gpu_alloc(WRITE_BYTES))
		|| !(clocks = xsdk_gpu_alloc(4096)) || !NT_SUCCESS(xsdk_shader_load(&pixel, sh_pixel, sizeof(sh_pixel)))) {
		xsdk_log_write("FAIL: the GPU");
		return 1;
	}
	uint32_t random = 1;
	uint32_t sums[SH_COUNT];
	for (int i = 0; i < SH_COUNT; i++)
		if (!NT_SUCCESS(xsdk_shader_load(&shaders[i], sh_code[i].words, sh_code[i].bytes)))
			return 1;
	encodings();
	for (int i = 0; i < READ_WORDS; i++)
		from[i] = random = random * 1664525 + 1013904223;
	__asm__ volatile("sync" ::: "memory");
	xsdk_gpu_invalidate(xsdk_gpu_address(from), READ_WORDS * 4);
	for (unsigned s = 0; s < sizeof(splits) / sizeof(splits[0]); s++) {
		set_split(splits[s].registers, splits[s].stepped);
		for (int i = 0; i < SH_COUNT; i++) {
			if (sh_code[i].registers > splits[s].registers)
				continue;
			times[s][i] = run(i, POINTS, 1, false) / POINTS;
			if (s == 0)
				sums[i] = sum_of(i);
		}
	}
	set_split(OWN_SPLIT, true);
	xsdk_log_write("ns a vertex, by the vertex shaders' registers of 128 (w: written once, s: stepped)");
	xsdk_log_write("| shader | ALU | fetches | registers | 64w | 112w | 64w | 112s | 64s | 32s | sum |");
	for (int i = 0; i < SH_COUNT; i++)
		xsdk_log_write("| %s | %d | %d | %d | %.2f | %.2f | %.2f | %.2f | %.2f | %.2f | %08x |", sh_code[i].name, sh_code[i].alu, sh_code[i].fetches,
			sh_code[i].registers, times[0][i], times[1][i], times[2][i], times[3][i], times[4][i], times[5][i], sums[i]);
	// The same reads alone and together have to give the same.
	for (int i = ENCODINGS + 1; i < SH_COUNT; i++) {
		const char *const comma = strrchr(sh_code[i].name, ',');
		if (comma && !strcmp(comma, ", together")) {
			const bool good = sums[i] == sums[i - 1];
			failures += !good;
			xsdk_log_write("%s: %s", good ? "PASS" : "FAIL", sh_code[i].name);
		}
	}
	static const int per_draw[] = { 16, 64, 256, 1024 };
	for (unsigned k = 0; k < sizeof(per_draw) / sizeof(per_draw[0]); k++) {
		const int draws = 16384 / per_draw[k] < 256 ? 16384 / per_draw[k] : 256, points = draws * per_draw[k];
		for (int i = ENCODINGS; i < ENCODINGS + 3; i += 2)
			xsdk_log_write("| %d draws of %d points, %s | together %.2f us a draw | a flush after each %.2f us |", draws, per_draw[k], sh_code[i].name,
				run(i, points, draws, false) / draws / 1000, run(i, points, draws, true) / draws / 1000);
	}
	xsdk_log_write("gpucost: %d failures", failures);
	(void)xsdk_gpu_close();
	return failures != 0;
}
