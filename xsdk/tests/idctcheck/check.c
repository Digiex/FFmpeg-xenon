// The 8x8 inverse DCTs (MPEG-1/2/4 and Motion JPEG's, WMV 8's, Xvid's) on random blocks: the results of those FFmpeg
// picks for this CPU (VMX128 on the console) must be the C functions', in the whole picture, so a write beside the
// block fails too. Then the time a call, for a block with 3 coefficients and for a full one.
// Then WMV 8's motion filters, against a plain version here.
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
#include "libavcodec/ppc/idctdsp_vmx128.h"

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

// WMV 8's motion as wmv2dec.c has it: half pixels by (-1, 9, 9, -1), rows first, the vertical filter over rows
// already rounded; a quarter in x is the average with the column of whole pixels beside it.
static int half_pel(const uint8_t *p, int step)
{
	const int v = (9 * (p[0] + p[step]) - (p[-step] + p[2 * step]) + 8) >> 4;
	return v < 0 ? 0 : v > 255 ? 255 : v;
}

static void motion(uint8_t *dst, const uint8_t *src, int x, int y)
{
	uint8_t rows[11 * 8];
	for (int i = 0; i < 11 * 8; i++)
		rows[i] = half_pel(src + (i / 8 - 1) * STRIDE + i % 8, 1);
	for (int i = 0; i < 64; i++) {
		const uint8_t *const s = src + i / 8 * STRIDE + i % 8, *const whole = s + (x == 3);
		const int across = y ? half_pel(rows + 8 + i, 8) : rows[8 + i], down = y ? half_pel(whole, STRIDE) : *whole;
		dst[i / 8 * STRIDE + i % 8] = x == 0 ? down : x == 2 ? across : (across + down + 1) >> 1;
	}
}

static bool check_motion(void)
{
	void (*tab[8])(uint8_t *, const uint8_t *, ptrdiff_t) = { 0 };
	static uint8_t source[STRIDE * ROWS] __attribute__((aligned(128)));
	bool good = true;
	ff_wmv2_mspel_init_vmx128(tab);
	for (int m = 1; m < 8; m++) {
		const int x = m & 3, y = m & 4 ? 2 : 0;
		int bad = 0;
		for (int round = 0; round < ROUNDS / 4; round++) {
			for (int i = 0; i < STRIDE * ROWS; i++)
				source[i] = round & 1 ? next(256) : 255 * next(2);
			const uint8_t *const s = source + 4 * STRIDE + 1 + next(20);
			const int at = 4 * STRIDE + 8 * next(3);
			memset(out, 0x5A, sizeof(out));
			motion(out[0] + at, s, x, y);
			tab[m](out[1] + at, s, STRIDE);
			bad += memcmp(out[0], out[1], sizeof(out[0])) != 0;
		}
		const double begin = now();
		for (int i = 0; i < TIMED; i++)
			tab[m](out[1] + 4 * STRIDE + 8, source + 4 * STRIDE + 5, STRIDE);
		xsdk_log_write("wmv2 motion %d,%d: %.0f ns%s", x, y, (now() - begin) * 1e9 / TIMED, bad ? " FAILED" : "");
		good &= !bad;
	}
	return good;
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
	checks++;
	failures += !check_motion();
	xsdk_log_write("idctcheck: %d checks, %d failures", checks, failures);
	return failures != 0;
}
