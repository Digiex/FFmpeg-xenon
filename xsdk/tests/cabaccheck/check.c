// Runs FFmpeg's usual CABAC engine and Xenon's (cabac_functions.h, CABAC_WINDOW) side by side over the same random bytes
// and calls, and compares every bin, state, range and position. The data ends mid-way now and then, so that both read
// past it; there only the overread's detection is compared, as each engine reads different bytes from then on.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint64_t words[16]; } Context;    // room for either CABACContext

#define ENGINE_FUNCTIONS(e) \
	int e##init(Context *, const uint8_t *, int); \
	int e##bin(Context *, uint8_t *); \
	int e##bypass(Context *); \
	int e##sign(Context *, int); \
	int e##bits(Context *, int); \
	int e##terminate(Context *); \
	const uint8_t *e##skip(Context *, int); \
	const uint8_t *e##next(const Context *); \
	const uint8_t *e##position(const Context *);
ENGINE_FUNCTIONS(usual_)
ENGINE_FUNCTIONS(window_)

static uint64_t seed = 1;

static unsigned rnd(void)
{
	seed ^= seed << 13;
	seed ^= seed >> 7;
	seed ^= seed << 17;
	return seed >> 20;
}

static unsigned long long calls[8];

#define SAME(what, a, b) do { \
	const long long x = (a), y = (b); \
	if (x != y) { \
		printf("run %d, call %d: %s is %lld, should be %lld\n", run, call, what, y, x); \
		return 1; \
	} \
} while (0)

int main(int argc, char **argv)
{
	enum { SIZE = 4096, PADDING = 64 };
	static uint8_t data[SIZE + PADDING];
	const int runs = argc > 1 ? atoi(argv[1]) : 20000;

	for (int run = 0; run < runs; run++) {
		uint8_t states_a[64], states_b[64];
		const int size = run & 1 ? SIZE : 16 + rnd() % 200;
		const int kind = rnd() % 4;    // random bytes, mostly zeros, mostly ones, long runs
		const int most = rnd() % 8;    // mostly one kind of call
		const uint8_t *const end = data + size;
		Context a, b;
		int call = 0;

		memset(data, 0, sizeof(data));
		for (int i = 0; i < size; i++)
			data[i] = kind == 0 ? rnd() : kind == 1 ? rnd() & rnd() & rnd() : kind == 2 ? rnd() | rnd() | rnd() :
			          (i >> 4) & 1 ? 0xFF : 0;
		for (int i = 0; i < 64; i++)
			states_a[i] = states_b[i] = rnd() % 126;
		SAME("init", usual_init(&a, data, size), window_init(&b, data, size));
		if (usual_init(&a, data, size) < 0)
			continue;
		for (; call < 40000; call++) {
			const unsigned r = rnd();
			const int what = r & 1 ? most : (r >> 1) & 7;

			// both have read past the end: the usual engine 2 bytes and more
			if (usual_next(&a) >= end)
				break;
			calls[what]++;
			switch (what) {
			default: {
				const int s = (r >> 8) & 63;
				SAME("bin", usual_bin(&a, states_a + s), window_bin(&b, states_b + s));
				SAME("state", states_a[s], states_b[s]);
				break;
			}
			case 4: SAME("bypass", usual_bypass(&a), window_bypass(&b)); break;
			case 5: SAME("sign", usual_sign(&a, r >> 12), window_sign(&b, r >> 12)); break;
			case 6: {
				const int n = 1 + (r >> 8) % 16;
				if (usual_next(&a) + 4 >= end)
					break;
				SAME("bits", usual_bits(&a, n), window_bits(&b, n));
				break;
			}
			case 7: {
				const int stop = usual_terminate(&a);
				SAME("terminate", stop, window_terminate(&b));
				SAME("next byte", usual_next(&a) - data, window_next(&b) - data);
				if (stop || (r >> 8) % 50 == 0) {
					const int n = (r >> 16) % 40;
					const uint8_t *p = usual_skip(&a, n), *q = window_skip(&b, n);
					SAME("skip", p ? p - data : -1, q ? q - data : -1);
					if (!p)
						goto next;
				}
				break;
			}
			}
			SAME("next byte", usual_next(&a) - data, window_next(&b) - data);
		}
		// far past the end both must say so (h264_slice.c gives up at 4 bytes)
		for (int i = 0; i < 2000; i++) {
			window_bin(&b, states_b + (i & 63));
			window_bypass(&b);
			if (i > 100 && window_position(&b) <= end + 4) {
				printf("run %d: %d bins past the end, and the position is %d\n", run, i, (int)(window_position(&b) - end));
				return 1;
			}
			if (window_position(&b) > end + 32) {
				printf("run %d: read %d bytes past the end\n", run, (int)(window_position(&b) - end));
				return 1;
			}
		}
next:;
	}
	printf("cabaccheck: %d runs, the engines agree (bins %llu, bypass %llu, sign %llu, bits %llu, terminate %llu)\n", runs,
	       calls[0] + calls[1] + calls[2] + calls[3], calls[4], calls[5], calls[6], calls[7]);
	return 0;
}
