// VC-1's DSP functions, and the half-pel and chroma ones it uses, on random blocks: the results of those FFmpeg picks
// for this CPU (VMX128 on the console) must be the C functions', in the whole buffer, so a write beside the block fails
// too. The transforms also get the largest coefficients they compute in halfwords. Then each one's time a call.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <libavutil/cpu.h>
#include <xsdk/log.h>

#include "libavcodec/h264chroma.h"
#include "libavcodec/hpeldsp.h"
#include "libavcodec/vc1dsp.h"

enum { STRIDE = 64, ROWS = 48, ROUNDS = 2000, TIMED = 20000 };

typedef struct Functions {
	VC1DSPContext vc1;
	HpelDSPContext hpel;
	H264ChromaContext chroma;
} Functions;

static Functions plain, fast;
static uint8_t source[STRIDE * ROWS] __attribute__((aligned(128)));
static uint8_t start[STRIDE * ROWS] __attribute__((aligned(128)));
static uint8_t out[2][STRIDE * ROWS] __attribute__((aligned(128)));
static int16_t coefficients[64] __attribute__((aligned(128)));
static int16_t block[2][64] __attribute__((aligned(128)));
static int checks, failures;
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

// Noise, black and white, or gentle slopes with steps, which the loop filter is for.
static void fill(uint8_t *pixels)
{
	const int kind = next(3), base = next(200), step = 1 + next(24);
	for (int i = 0; i < STRIDE * ROWS; i++)
		pixels[i] = kind == 0 ? next(256) : kind == 1 ? next(2) * 255
		          : base + next(3) + ((i / 8 + i / STRIDE / 4) & 1) * step;
}

// Whether basis function k of a transform of n (4 or 8) points is negative at x: the sign of cos((2x + 1) k pi / 2n).
static bool negative(int n, int k, int x)
{
	const int turn = (2 * x + 1) * k % (4 * n);
	return turn > n && turn < 3 * n;
}

// Every coefficient as large as the halfword transforms take (710), or one less or more, its sign that of the basis
// functions at one pixel: the largest sums there are.
static void fill_largest(void)
{
	const int size = 709 + next(3), wide = 4 << next(2), high = 4 << next(2), x = next(wide), y = next(high);
	const bool flip = next(2);
	for (int i = 0; i < 64; i++) {
		const bool minus = flip ^ negative(wide, i % 8 % wide, x) ^ negative(high, i / 8 % high, y);
		coefficients[i] = minus ? -size : size;
	}
}

static void fill_coefficients(void)
{
	if (next(3) == 0) {
		fill_largest();
		return;
	}
	static const int ranges[] = { 16, 100, 700, 720, 1500, 32768 };
	const int range = ranges[next(6)], density = 1 + next(64);
	for (int i = 0; i < 64; i++)
		coefficients[i] = (int)next(64) < density ? (int)next(2 * range) - range : 0;
}

static void result(const char *name, bool same)
{
	checks++;
	if (same)
		return;
	if (++failures <= 40)
		xsdk_log_write("FAILED: %s", name);
}

// Runs a call of both, on copies of the same picture (d) and coefficients (b), and compares; then times them.
#define CHECK(name, member, ...)                                                                                    \
	do {                                                                                                           \
		bool same = true;                                                                                          \
		double seconds[2];                                                                                         \
		for (int round = 0; round < ROUNDS && same; round++) {                                                     \
			fill(source);                                                                                          \
			fill(start);                                                                                           \
			fill_coefficients();                                                                                   \
			const int at = next(16), sx = next(16), rnd = next(2), pq = 1 + next(31);                              \
			const int qx = 2 * next(4), qy = 2 * next(4), ex = next(8), ey = next(8);                              \
			(void)at, (void)sx, (void)rnd, (void)pq, (void)qx, (void)qy, (void)ex, (void)ey;                       \
			for (int f = 0; f < 2; f++) {                                                                          \
				const Functions *const use = f ? &fast : &plain;                                                   \
				uint8_t *const d = out[f] + 8 * STRIDE + 16;                                                       \
				const uint8_t *const s = source + 8 * STRIDE + 16 + sx;                                            \
				int16_t *const b = block[f];                                                                       \
				(void)s, (void)b, (void)d;                                                                         \
				memcpy(out[f], start, sizeof(start));                                                              \
				memcpy(b, coefficients, sizeof(coefficients));                                                     \
				use->member(__VA_ARGS__);                                                                          \
			}                                                                                                      \
			same = memcmp(out[0], out[1], sizeof(start)) == 0 && (!IN_PLACE || !memcmp(block[0], block[1], 128));  \
		}                                                                                                          \
		result(name, same);                                                                                        \
		for (int i = 0; i < 64; i++)                                                                               \
			coefficients[i] = i % 8 < 4 && i < 32 ? 40 - 3 * i : 0;                                               \
		for (int f = 0; f < 2; f++) {                                                                              \
			const Functions *const use = f ? &fast : &plain;                                                       \
			const int at = 0, sx = 5, rnd = 0, pq = 6, qx = 2, qy = 4, ex = 3, ey = 5;                             \
			uint8_t *const d = out[f] + 8 * STRIDE + 16;                                                           \
			const uint8_t *const s = source + 8 * STRIDE + 16 + sx;                                                \
			int16_t *const b = block[f];                                                                           \
			(void)at, (void)rnd, (void)pq, (void)qx, (void)qy, (void)ex, (void)ey, (void)s, (void)b, (void)d;      \
			memcpy(b, coefficients, sizeof(coefficients));                                                         \
			const double begin = now();                                                                            \
			for (int i = 0; i < TIMED; i++)                                                                        \
				use->member(__VA_ARGS__);                                                                          \
			seconds[f] = now() - begin;                                                                            \
		}                                                                                                          \
		xsdk_log_write("| %s | %.0f | %.0f | %.1f |%s", name, seconds[0] * 1e9 / TIMED, seconds[1] * 1e9 / TIMED,  \
			seconds[0] / seconds[1], same ? "" : " FAILED");                                                       \
	} while (0)

int main(void)
{
	char name[64];
	av_force_cpu_flags(0);
	ff_vc1dsp_init(&plain.vc1);
	ff_hpeldsp_init(&plain.hpel, 0);
	ff_h264chroma_init(&plain.chroma, 8);
	av_force_cpu_flags(-1);
	ff_vc1dsp_init(&fast.vc1);
	ff_hpeldsp_init(&fast.hpel, 0);
	ff_h264chroma_init(&fast.chroma, 8);
	xsdk_log_write("vc1check: cpu flags %x", (unsigned)av_get_cpu_flags());
	xsdk_log_write("| function | C, ns | this CPU's, ns | times |");

#define IN_PLACE true
	CHECK("inv_trans_8x8", vc1.vc1_inv_trans_8x8, b);
#undef IN_PLACE
#define IN_PLACE false
	CHECK("inv_trans_8x4", vc1.vc1_inv_trans_8x4, d + (at & 8), STRIDE, b + (at & 1) * 32);
	CHECK("inv_trans_4x8", vc1.vc1_inv_trans_4x8, d + (at & 12), STRIDE, b + (at & 1) * 4);
	CHECK("inv_trans_4x4", vc1.vc1_inv_trans_4x4, d + (at & 12), STRIDE, b + (at & 1) * 4 + (at & 2) * 16);
	CHECK("inv_trans_8x8_dc", vc1.vc1_inv_trans_8x8_dc, d + (at & 8), STRIDE, b);
	CHECK("inv_trans_8x4_dc", vc1.vc1_inv_trans_8x4_dc, d + (at & 8), STRIDE, b);
	CHECK("inv_trans_4x8_dc", vc1.vc1_inv_trans_4x8_dc, d + (at & 12), STRIDE, b);
	CHECK("inv_trans_4x4_dc", vc1.vc1_inv_trans_4x4_dc, d + (at & 12), STRIDE, b);
	CHECK("v_loop_filter4", vc1.vc1_v_loop_filter4, d + (at & 12), STRIDE, pq);
	CHECK("v_loop_filter8", vc1.vc1_v_loop_filter8, d + (at & 8), STRIDE, pq);
	CHECK("v_loop_filter16", vc1.vc1_v_loop_filter16, d, STRIDE, pq);
	CHECK("h_loop_filter4", vc1.vc1_h_loop_filter4, d + (at & 12), STRIDE, pq);
	CHECK("h_loop_filter8", vc1.vc1_h_loop_filter8, d + (at & 8), STRIDE, pq);
	CHECK("h_loop_filter16", vc1.vc1_h_loop_filter16, d + (at & 8), STRIDE, pq);
	for (int size = 0; size < 2; size++)
		for (int mode = 0; mode < 16; mode++) {
			const int mask = size ? 8 : 0;
			snprintf(name, sizeof(name), "put_mspel%d_mc%d%d", size ? 8 : 16, mode & 3, mode >> 2);
			CHECK(name, vc1.put_vc1_mspel_pixels_tab[size][mode], d + (at & mask), s, STRIDE, rnd);
			snprintf(name, sizeof(name), "avg_mspel%d_mc%d%d", size ? 8 : 16, mode & 3, mode >> 2);
			CHECK(name, vc1.avg_vc1_mspel_pixels_tab[size][mode], d + (at & mask), s, STRIDE, rnd);
		}
	CHECK("put_no_rnd_chroma8", vc1.put_no_rnd_vc1_chroma_pixels_tab[0], d + (at & 8), s, STRIDE, 8, qx, qy);
	CHECK("avg_no_rnd_chroma8", vc1.avg_no_rnd_vc1_chroma_pixels_tab[0], d + (at & 8), s, STRIDE, 8, qx, qy);
	CHECK("put_no_rnd_chroma8, eighths", vc1.put_no_rnd_vc1_chroma_pixels_tab[0], d + (at & 8), s, STRIDE, 4, ex, ey);
	CHECK("avg_no_rnd_chroma8, eighths", vc1.avg_no_rnd_vc1_chroma_pixels_tab[0], d + (at & 8), s, STRIDE, 4, ex, ey);
	CHECK("put_chroma8", chroma.put_h264_chroma_pixels_tab[0], d + (at & 8), s, STRIDE, 8, qx, qy);
	CHECK("avg_chroma8", chroma.avg_h264_chroma_pixels_tab[0], d + (at & 8), s, STRIDE, 8, qx, qy);
	CHECK("put_chroma8, eighths", chroma.put_h264_chroma_pixels_tab[0], d + (at & 8), s, STRIDE, 4, ex, ey);
	CHECK("avg_chroma8, eighths", chroma.avg_h264_chroma_pixels_tab[0], d + (at & 8), s, STRIDE, 4, ex, ey);
	for (int size = 0; size < 2; size++)
		for (int mode = 0; mode < 4; mode++) {
			const int mask = size ? 8 : 0, h = size ? 8 : 16;
			snprintf(name, sizeof(name), "put_pixels%d %d", size ? 8 : 16, mode);
			CHECK(name, hpel.put_pixels_tab[size][mode], d + (at & mask), s, STRIDE, h >> (at & 1));
			snprintf(name, sizeof(name), "avg_pixels%d %d", size ? 8 : 16, mode);
			CHECK(name, hpel.avg_pixels_tab[size][mode], d + (at & mask), s, STRIDE, h >> (at & 1));
			snprintf(name, sizeof(name), "put_no_rnd_pixels%d %d", size ? 8 : 16, mode);
			CHECK(name, hpel.put_no_rnd_pixels_tab[size][mode], d + (at & mask), s, STRIDE, h >> (at & 1));
			if (!size) {
				snprintf(name, sizeof(name), "avg_no_rnd_pixels16 %d", mode);
				CHECK(name, hpel.avg_no_rnd_pixels_tab[mode], d, s, STRIDE, h >> (at & 1));
			}
		}
	xsdk_log_write("vc1check: %d functions, %d differ from C", checks, failures);
	return failures ? 1 : 0;
}
