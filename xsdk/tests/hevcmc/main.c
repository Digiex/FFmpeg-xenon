// What HEVC Main 10's motion compensation costs on the graphics chip: real pictures' vectors (samples/*.mv, one of 8x8
// each), made-up references, checked to the bit against plain C and timed.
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

#include "shaders.h"

enum { PAD = 32, REFS = 5, MAX_ROW = 4608, UNIT_WORDS = 4, WIDE = 0, NARROW = 20, CHROMA = 40 };
enum { PM4_WAIT_REG_MEM = 0x3C, PM4_EVENT_WRITE = 0x46, CACHE_FLUSH = 6, WAIT_UNTIL = 0x05C8, SQ_GPR_MANAGEMENT = 0x0D00,
	COHER_SIZE_HOST = 0x0A2F, COHER_BASE_HOST = 0x0A30, COHER_STATUS_HOST = 0x0A31, COHER_ACTIONS = 0x03000100,
	WAIT_3D_IDLE_CLEAN = 1 << 17, MOST_POINTS = 65532 };

typedef struct { int16_t used, refs, mv[2][2]; } Vector;

static const int8_t luma_taps[4][8] = { { 0, 0, 0, 64 }, { -1, 4, -10, 58, 17, -5, 1, 0 }, { -1, 4, -11, 40, 40, -11, 4, -1 },
	{ 0, 1, -5, 17, 58, -10, 4, -1 } };
static const int8_t chroma_taps[8][4] = { { 0, 64 }, { -2, 58, 10, -2 }, { -4, 54, 16, -2 }, { -6, 46, 28, -4 },
	{ -4, 36, 36, -4 }, { -4, 28, 46, -6 }, { -2, 16, 54, -4 }, { -2, 10, 58, -2 } };

static XsdkShader shaders[SH_COUNT], pixel;
static volatile uint32_t *references, *picture, *entries, *taps, *clocks;
static uint16_t *cpu;       // the references, rows of width + 2 * PAD, luma then Cb then Cr
static uint16_t *wanted;    // a picture in blocks
static Vector *vectors;
static int width, height, across, blocks, checks, failures;
static uint32_t capacity, used_entries;
static int first[2][20], count[2][20];

static double now_ms(void) { struct timespec t; (void)clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000.0 + t.tv_nsec / 1e6; }

static int plane_w(int c) { return (width >> !!c) + 2 * PAD; }
static int plane_h(int c) { return (height >> !!c) + 2 * PAD; }
static uint32_t plane_at(int ref, int c)  // in samples of cpu
{
	uint32_t at = ref * (plane_w(0) * plane_h(0) + 2 * plane_w(1) * plane_h(1));
	return at + (c ? plane_w(0) * plane_h(0) + (c - 1) * plane_w(1) * plane_h(1) : 0);
}

static uint32_t chroma_row(uint32_t pitch) { return pitch / 2; }
static uint32_t frame_bytes(uint32_t pitch) { return pitch * plane_h(0) + 2 * chroma_row(pitch) * plane_h(1); }
static uint32_t gpu_plane(uint32_t pitch, int ref, int c)
{
	return ref * frame_bytes(pitch) + (c ? pitch * plane_h(0) + (c - 1) * chroma_row(pitch) * plane_h(1) : 0);
}

static int clip(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// The 14-bit prediction of a block, as the standard has it (8.5.3.3.3).
static void predict(int *to, int c, int ref, int x, int y, int mx, int my)
{
	const int size = c ? 4 : 8, n = c ? 4 : 8, before = n / 2 - 1, bits = c ? 3 : 2, w = plane_w(c);
	const uint16_t *const from = cpu + plane_at(ref, c) + (y + (my >> bits) + PAD) * w + x + (mx >> bits) + PAD;
	const int fx = mx & ((1 << bits) - 1), fy = my & ((1 << bits) - 1);
	const int8_t *const tx = c ? chroma_taps[fx] : luma_taps[fx], *const ty = c ? chroma_taps[fy] : luma_taps[fy];
	int rows[15][8];
	for (int j = 0; j < size + n - 1; j++)
		for (int i = 0; i < size; i++) {
			const uint16_t *const p = from + (j - before) * w + i;
			int sum = 0;
			if (!fx) { rows[j][i] = fy ? p[0] : p[0] << 4; continue; }
			for (int k = 0; k < n; k++)
				sum += tx[k] * p[k - before];
			rows[j][i] = sum >> 2;
		}
	for (int j = 0; j < size; j++)
		for (int i = 0; i < size; i++) {
			int sum = 0;
			if (!fy) { to[j * size + i] = rows[j + before][i]; continue; }
			for (int k = 0; k < n; k++)
				sum += ty[k] * rows[j + k][i];
			to[j * size + i] = sum >> (fx ? 6 : 2);
		}
}

static void clamp_vector(const Vector *v, int k, int x, int y, int *mx, int *my)
{
	// So far out every sample is the border's.
	*mx = clip(v->mv[k][0], (-16 - x) * 4, (width + 8 - x) * 4);
	*my = clip(v->mv[k][1], (-16 - y) * 4, (height + 8 - y) * 4);
}

static int reference_of(const Vector *v, int k)
{
	const int poc = (int8_t)(v->refs >> 8 * k);
	return (poc < 0 ? -poc : poc + 2) % REFS;
}

static void on_cpu(void)
{
	memset(wanted, 0, blocks * 192);  // what isn't predicted from others
	for (int b = 0; b < blocks; b++) {
		const Vector *const v = &vectors[b];
		const int x = b % across * 8, y = b / across * 8;
		for (int c = 0; c < 3 && v->used; c++) {
			const int size = c ? 4 : 8;
			int sum[64] = { 0 }, part[64], lists = 0;
			for (int k = 0; k < 2; k++) {
				if (!(v->used >> k & 1))
					continue;
				int mx, my;
				clamp_vector(v, k, x, y, &mx, &my);
				predict(part, c, reference_of(v, k), c ? x / 2 : x, c ? y / 2 : y, mx, my);
				for (int i = 0; i < size * size; i++)
					sum[i] += part[i];
				lists++;
			}
			uint16_t *const to = wanted + (c ? blocks * 64 + b * 32 + (c - 1) * 16 : b * 64);
			for (int j = 0; j < size; j++)
				for (int i = 0; i < size; i++)
					to[(i / 4 * 8 + j) * 4 + i % 4] = clip((sum[j * size + i] + (lists == 2 ? 16 : 8)) >> (lists == 2 ? 5 : 4), 0, 1023);
		}
	}
}

// Blocks in the order of rows, or of 64x64 and within them of 32, 16 and 8.
static int block_at(int i, bool nested)
{
	if (!nested)
		return i;
	static int *order;
	if (!order) {
		order = malloc(blocks * sizeof(*order));
		int n = 0;
		for (int cy = 0; cy * 8 < height; cy += 8)
			for (int cx = 0; cx < across; cx += 8)
				for (int k = 0; k < 64; k++) {
					const int x = cx + ((k & 1) | (k >> 1 & 2) | (k >> 2 & 4)), y = cy + ((k >> 1 & 1) | (k >> 2 & 2) | (k >> 3 & 4));
					if (x < across && y * 8 < height)
						order[n++] = y * across + x;
				}
	}
	return order[i];
}

static double make_lists(uint32_t pitch, bool nested)
{
	const double start = now_ms();
	used_entries = 0;
	memset(count, 0, sizeof(count));
	for (int pass = 0; pass < 2; pass++) {
		static int next[2][20];
		for (int n = 0; n < blocks; n++) {
			const int b = block_at(n, nested);
			const Vector *const v = &vectors[b];
			if (!v->used)
				continue;
			const int x = b % across * 8, y = b / across * 8;
			for (int c = 0; c < 2; c++) {
				const int bits = c ? 3 : 2, before = c ? 1 : 3;
				uint32_t words[4] = { 0, 0, b, 0 };
				int bin = 0, lists = 0;
				for (int k = 0; k < 2; k++) {
					if (!(v->used >> k & 1))
						continue;
					int mx, my;
					clamp_vector(v, k, x, y, &mx, &my);
					const int fx = mx & ((1 << bits) - 1), fy = my & ((1 << bits) - 1);
					const int sx = (c ? x / 2 : x) + (mx >> bits) + PAD - (fx ? before : 0), sy = (c ? y / 2 : y) + (my >> bits) + PAD - (fy ? before : 0);
					words[lists] = (gpu_plane(pitch, reference_of(v, k), c) + sy * (c ? chroma_row(pitch) : pitch)) / 4 + (sx >> 1);
					const uint32_t row = c ? 4 : 0;
					words[3] |= ((row + fx) | (sx & 1) << 7) << (24 - 16 * lists) | (row + fy) << (16 - 16 * lists);
					bin |= ((fx ? 1 : 0) | (fy ? 2 : 0)) << 2 * lists;
					lists++;
				}
				bin += lists == 2 ? 4 : 0;
				if (!pass) { count[c][bin]++; continue; }
				volatile uint32_t *const to = entries + next[c][bin]++ * UNIT_WORDS;
				for (int i = 0; i < 4; i++)
					to[i] = words[i];
			}
		}
		for (int c = 0; c < 2 && !pass; c++)
			for (int i = 0; i < 20; i++) {
				first[c][i] = next[c][i] = used_entries;
				used_entries += count[c][i];
			}
	}
	xsdk_gpu_invalidate(xsdk_gpu_address(entries), used_entries * UNIT_WORDS * 4);
	return now_ms() - start;
}

static void share(int from, int to)
{
	for (int i = from; i != to;) {
		i += to > from ? 1 : -1;
		const uint32_t split = i << 12 | (128 - i) << 4;
		volatile uint32_t *const p = xsdk_gpu_reserve(13);
		p[0] = WAIT_UNTIL; p[1] = WAIT_3D_IDLE_CLEAN;
		p[2] = 7 << 16 | 1 << 15 | SQ_GPR_MANAGEMENT;
		for (int k = 0; k < 8; k++)
			p[3 + k] = split | 1;
		p[11] = SQ_GPR_MANAGEMENT; p[12] = split;
	}
}

static void flush(uint32_t address, uint32_t bytes)
{
	const uint32_t words[] = { WAIT_UNTIL, WAIT_3D_IDLE_CLEAN, xsdk_gpu_type3(PM4_EVENT_WRITE, 1), CACHE_FLUSH,
		COHER_STATUS_HOST, COHER_ACTIONS, COHER_SIZE_HOST, (bytes + 8191) & ~4095u, COHER_BASE_HOST, address & ~4095u,
		xsdk_gpu_type3(PM4_WAIT_REG_MEM, 5), 3, COHER_STATUS_HOST, 0, 0x80000000, 8, WAIT_UNTIL, WAIT_3D_IDLE_CLEAN };
	volatile uint32_t *const p = xsdk_gpu_reserve(sizeof(words) / 4);
	for (unsigned i = 0; i < sizeof(words) / 4; i++)
		p[i] = words[i];
	xsdk_gpu_invalidate(address, bytes);
}

static void draw_all(uint32_t pitch, bool wide, int planes)
{
	const uint32_t bytes = blocks * 192;
	const union { uint32_t words[4]; float floats[4]; } stream = { { 0x40000000 | xsdk_gpu_address(picture) >> 2, 0x4B000000,
		0x4B000000 | 3 << 16 | 26 << 8 | 2, 0x4B000000 | bytes / 8 } };
	xsdk_gpu_set_vertex_constants(0, stream.floats, 1);
	xsdk_gpu_set_vertex_constants(SH_LITERALS, sh_literals[0], SH_LITERAL_COUNT);
	for (int c = 0; c < 2; c++) {
		if (!(planes >> c & 1))
			continue;
		const uint32_t row = c ? chroma_row(pitch) : pitch;
		float k[5][4] = { { row * (plane_h(1)) / 4, blocks * 16, 0, 0 } };
		for (int i = 0; i < 16; i++)
			k[1 + i / 4][i % 4] = i * (row / 4);
		xsdk_gpu_set_vertex_constants(1, k[0], 5);
		xsdk_gpu_set_vertices(1, xsdk_gpu_address(taps), 12 * 16);
		xsdk_gpu_set_vertices(2, xsdk_gpu_address(references), capacity);
		for (int i = 0; i < 20; i++) {
			if (!count[c][i])
				continue;
			const bool eight = !c && wide && i < 4;
			const int shader = (c ? CHROMA : eight ? WIDE : NARROW) + i;
			xsdk_gpu_set_shaders(&shaders[shader], &pixel);
			const uint32_t each = eight ? 1 : 2;
			for (int at = 0; at < count[c][i]; at += MOST_POINTS / 2) {
				const int n = count[c][i] - at < MOST_POINTS / 2 ? count[c][i] - at : MOST_POINTS / 2;
				xsdk_gpu_set_vertices(0, xsdk_gpu_address(entries) + (first[c][i] + at) * UNIT_WORDS * 4, n * UNIT_WORDS * 4);
				xsdk_gpu_draw(XSDK_PRIMITIVE_POINT_LIST, n * each);
			}
		}
	}
	flush(xsdk_gpu_address(picture), bytes);
}

static void load_references(uint32_t pitch)
{
	for (int r = 0; r < REFS; r++)
		for (int c = 0; c < 3; c++)
			for (int y = 0; y < plane_h(c); y++) {
				const uint32_t *const from = (const uint32_t *)(cpu + plane_at(r, c) + y * plane_w(c));
				volatile uint32_t *const to = references + (gpu_plane(pitch, r, c) + y * (c ? chroma_row(pitch) : pitch)) / 4;
				for (int i = 0; i < plane_w(c) / 2; i++)
					to[i] = from[i];
			}
	xsdk_gpu_invalidate(xsdk_gpu_address(references), capacity);
}

static bool finished(void) { return NT_SUCCESS(xsdk_gpu_wait(xsdk_gpu_fence(), 60000)); }

static bool timed(const char *name, uint32_t pitch, bool nested, bool wide, int registers, bool verify)
{
	const double list_ms = make_lists(pitch, nested);
	double ms[2];
	if (verify)
		for (int i = 0; i < blocks * 48; i++)
			picture[i] = 0;
	xsdk_gpu_set_target(1280, 720);
	for (int c = 0; c < 2; c++) {
		if (registers != 64)
			share(64, registers);
		xsdk_gpu_write_clock(xsdk_gpu_address(clocks), true);
		draw_all(pitch, wide, 1 << c);
		xsdk_gpu_write_clock(xsdk_gpu_address(clocks + 4), true);
		if (registers != 64)
			share(registers, 64);
		if (!finished()) {
			xsdk_log_write("FAIL: the GPU doesn't finish");
			return false;
		}
		ms[c] = (xsdk_gpu_clock_value(clocks + 4) - xsdk_gpu_clock_value(clocks)) / 498750.0;
	}
	xsdk_log_write("| %s | pitch %u | %s | %s | %d registers | luma %.2f ms | chroma %.2f ms | lists %.2f ms |", name,
		(unsigned)pitch, nested ? "nested" : "rows", wide ? "wide" : "narrow", registers, ms[0], ms[1], list_ms);
	if (verify) {
		int wrong = 0;
		static uint32_t part[1024];
		for (int i = 0; i < blocks * 48; i += 1024) {
			const int n = blocks * 48 - i < 1024 ? blocks * 48 - i : 1024;
			for (int k = 0; k < n; k++)
				part[k] = picture[i + k];
			for (int k = 0; k < n; k++)
				if (part[k] != ((const uint32_t *)wanted)[i + k] && wrong++ < 4)
					xsdk_log_write("  word %d: %08X, wanted %08X", i + k, (unsigned)part[k], (unsigned)((const uint32_t *)wanted)[i + k]);
		}
		checks++; failures += wrong != 0;
		xsdk_log_write("%s: %s, %d words wrong", wrong ? "FAIL" : "PASS", name, wrong);
	}
	return true;
}

static bool load(const char *name)
{
	char path[128];
	snprintf(path, sizeof(path), "samples/%s", name);
	FILE *const file = fopen(path, "rb");
	int32_t head[2];
	if (!file || fread(head, 4, 2, file) != 2)
		return false;
	head[0] = __builtin_bswap32(head[0]); head[1] = __builtin_bswap32(head[1]);
	const bool again = !cpu;
	across = head[0]; blocks = head[0] * head[1]; width = head[0] * 8; height = head[1] * 8;
	if (again) {
		const uint32_t samples = plane_at(REFS, 0);
		cpu = memalign(128, samples * 2); wanted = memalign(128, blocks * 192); vectors = malloc(blocks * sizeof(*vectors));
		capacity = REFS * frame_bytes(4352);
		references = xsdk_gpu_alloc(capacity); picture = xsdk_gpu_alloc(blocks * 192);
		entries = xsdk_gpu_alloc(blocks * 2 * UNIT_WORDS * 4); taps = xsdk_gpu_alloc(12 * 16); clocks = xsdk_gpu_alloc(64);
		if (!cpu || !wanted || !vectors || !references || !picture || !entries || !taps || !clocks)
			return false;
		uint32_t state = 12345;
		for (int r = 0; r < REFS; r++)
			for (int c = 0; c < 3; c++)
				for (int y = 0; y < plane_h(c); y++)
					for (int x = 0; x < plane_w(c); x++) {
						const int px = clip(x - PAD, 0, plane_w(c) - 2 * PAD - 1), py = clip(y - PAD, 0, plane_h(c) - 2 * PAD - 1);
						state = (uint32_t)(px * 73856093) ^ (uint32_t)(py * 19349663) ^ (uint32_t)((r * 3 + c) * 83492791);
						state ^= state >> 13; state *= 0x5BD1E995; state ^= state >> 15;
						// Half of it extremes, for the filters' range.
						cpu[plane_at(r, c) + y * plane_w(c) + x] = state & 0x10000 ? state & 0x20000 ? 1023 : 0 : state & 1023;
					}
		int16_t rows[12][8] = { { 0 } };
		for (int i = 0; i < 4; i++) for (int k = 0; k < 8; k++) rows[i][k] = luma_taps[i][k];
		for (int i = 0; i < 8; i++) for (int k = 0; k < 4; k++) rows[4 + i][k] = chroma_taps[i][k];
		for (int i = 0; i < 48; i++) taps[i] = ((const uint32_t *)rows)[i];
		xsdk_gpu_invalidate(xsdk_gpu_address(taps), sizeof(rows));
	}
	const bool good = fread(vectors, sizeof(*vectors), blocks, file) == (size_t)blocks;
	fclose(file);
	for (int i = 0; i < blocks * 6; i++) {
		uint16_t *const p = (uint16_t *)vectors + i;
		*p = __builtin_bswap16(*p);
	}
	return good;
}

int main(void)
{
	if (!NT_SUCCESS(xsdk_gpu_open()))
		return 1;
	bool good = NT_SUCCESS(xsdk_shader_load(&pixel, sh_pixel, sizeof(sh_pixel)));
	for (int i = 0; i < SH_COUNT; i++)
		if (sh_code[i].words && !NT_SUCCESS(xsdk_shader_load(&shaders[i], sh_code[i].words, sh_code[i].bytes))) {
			xsdk_log_write("shader %d (%u bytes) doesn't load", i, (unsigned)sh_code[i].bytes);
			good = false;
		}
	FILE *const list = fopen("samples/list.txt", "r");
	char name[64];
	int quick = 0;
	while (good && list && fscanf(list, "%63s", name) == 1) {
		if (!strcmp(name, "quick")) { quick = 1; continue; }
		if (!(good = load(name))) { xsdk_log_write("FAIL: %s doesn't load", name); break; }
		const double start = now_ms();
		on_cpu();
		int bi = 0, uni = 0;
		for (int i = 0; i < blocks; i++) { bi += vectors[i].used == 3; uni += vectors[i].used == 1 || vectors[i].used == 2; }
		xsdk_log_write("%s: %dx%d, %d blocks with one reference, %d with two; plain C %.0f ms", name, width, height, uni, bi, now_ms() - start);
		load_references(4096);
		good = timed(name, 4096, false, false, 64, true) && timed(name, 4096, false, true, 64, true);
		if (quick)
			continue;
		good = good && timed(name, 4096, true, true, 64, false) && timed(name, 4096, false, true, 96, false);
		load_references(4352);
		good = good && timed(name, 4352, false, true, 64, true) && timed(name, 4352, true, true, 64, false) && timed(name, 4352, true, true, 96, true);
	}
	xsdk_log_write("hevcmc: %d checks, %d failures%s", checks, failures, good ? "" : ", stopped early");
	(void)xsdk_gpu_close();
	return failures || !good;
}
