// The 8x8 inverse DCTs (MPEG-1/2/4 and Motion JPEG's, WMV 8's, Xvid's) on random blocks: the results of those FFmpeg
// picks for this CPU (VMX128 on the console) must be the C functions', in the whole picture, so a write beside the
// block fails too. Then the time a call, for a block with 3 coefficients and for a full one.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <libavutil/cpu.h>
#include <xsdk/log.h>

#include "libavcodec/avcodec.h"
#include "libavcodec/idctdsp.h"
#include "libavcodec/wmv2dsp.h"

enum { STRIDE = 32, ROWS = 24, ROUNDS = 40000, TIMED = 20000 };

static uint8_t start[STRIDE * ROWS] __attribute__((aligned(128)));
static uint8_t out[2][STRIDE * ROWS] __attribute__((aligned(128)));
static int16_t coefficients[64] __attribute__((aligned(128)));
static int16_t block[2][64] __attribute__((aligned(128)));
static uint32_t seed = 1;

static uint32_t next(uint32_t below)
{
	seed ^= seed << 13;
	seed ^= seed >> 17;
	seed ^= seed << 5;
	return (seed >> 4) % below;
}

static double now(void)
{
	struct timespec time;
	clock_gettime(CLOCK_MONOTONIC, &time);
	return time.tv_sec + time.tv_nsec * 1e-9;
}

// A few coefficients or many, in the upper left quarter, the first row, or anywhere, up to twice what a stream has.
static void fill_coefficients(void)
{
	static const int ranges[] = { 5, 40, 300, 2048, 4096 };
	const int range = ranges[next(5)], density = 1 + next(64), where = next(4);
	for (int i = 0; i < 64; i++) {
		const bool there = where == 0 ? i % 8 < 4 && i < 32 : where == 1 ? i < 8 : where == 2 ? i == 0 : true;
		coefficients[i] = there && (int)next(64) < density ? (int)next(2 * range + 1) - range : 0;
	}
	if (where == 2)
		coefficients[0] = (int)next(33) - 16;
}

static void set_up(IDCTDSPContext *dsp, int algorithm, bool wmv2)
{
	static AVCodecContext codec;
	memset(&codec, 0, sizeof(codec));
	codec.idct_algo = algorithm;
	codec.bits_per_raw_sample = 8;
	ff_idctdsp_init(dsp, &codec);
	if (wmv2)
		ff_wmv2dsp_init(dsp);
}

static void run(const IDCTDSPContext *dsp, int function, uint8_t *dest, int16_t *coefs)
{
	if (function == 0)
		dsp->idct_put(dest, STRIDE, coefs);
	else if (function == 1)
		dsp->idct_add(dest, STRIDE, coefs);
	else
		dsp->idct(coefs);
}

int main(void)
{
	static const struct { const char *name; int algorithm; bool wmv2; } kinds[] = {
		{ "simple", FF_IDCT_AUTO, false }, { "wmv2", FF_IDCT_AUTO, true }, { "xvid", FF_IDCT_XVID, false },
	};
	static const char *const functions[] = { "put", "add", "in place" };
	int checks = 0, failures = 0;

	xsdk_log_write("| IDCT | few: C, ns | VMX128 | full: C, ns | VMX128 |");
	for (int k = 0; k < 3; k++) {
		IDCTDSPContext dsp[2];
		av_force_cpu_flags(0);
		set_up(&dsp[0], kinds[k].algorithm, kinds[k].wmv2);
		av_force_cpu_flags(-1);
		set_up(&dsp[1], kinds[k].algorithm, kinds[k].wmv2);
		for (int f = 0; f < 3; f++) {
			if (!dsp[0].idct && f == 2)
				continue;
			int bad = 0;
			double ns[2][2];
			for (int round = 0; round < ROUNDS; round++) {
				const int at = 4 * STRIDE + 8 * next(3);
				fill_coefficients();
				for (int i = 0; i < STRIDE * ROWS; i++)
					start[i] = round & 1 ? next(256) : 255 * next(2);
				for (int v = 0; v < 2; v++) {
					memcpy(out[v], start, sizeof(start));
					memcpy(block[v], coefficients, sizeof(coefficients));
					run(&dsp[v], f, out[v] + at, block[v]);
				}
				if (memcmp(out[0], out[1], sizeof(start)) || (f == 2 && memcmp(block[0], block[1], sizeof(block[0]))))
					bad++;
			}
			checks++;
			failures += bad != 0;
			for (int full = 0; full < 2; full++) {
				for (int i = 0; i < 64; i++)
					coefficients[i] = full ? (i * 37 & 63) - 31 : i == 0 ? 400 : i == 1 || i == 8 ? 40 : 0;
				for (int v = 0; v < 2; v++) {
					const double begin = now();
					for (int i = 0; i < TIMED; i++) {
						memcpy(block[v], coefficients, sizeof(coefficients));
						run(&dsp[v], f, out[v] + 4 * STRIDE + 8, block[v]);
					}
					ns[full][v] = (now() - begin) * 1e9 / TIMED;
				}
			}
			xsdk_log_write("| %s %s | %.0f | %.0f | %.0f | %.0f |%s", kinds[k].name, functions[f], ns[0][0], ns[0][1],
				ns[1][0], ns[1][1], bad ? " FAILED" : dsp[0].idct_put == dsp[1].idct_put ? " same function" : "");
			if (bad)
				xsdk_log_write("FAILED: %d of %d blocks", bad, ROUNDS);
		}
	}
	xsdk_log_write("idctcheck: %d checks, %d failures", checks, failures);
	return failures != 0;
}
