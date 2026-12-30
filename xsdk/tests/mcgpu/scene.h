// The frame and the partitions the test and the UI hook both use, so their results can be compared.
#include <stdint.h>

#include "mc.h"

enum {
	MC_SEED = 20261230,
};

static inline uint32_t mc_roll(uint32_t *state)
{
	*state ^= *state << 13;
	*state ^= *state >> 17;
	*state ^= *state << 5;
	return *state;
}

static inline int mc_limit(int value, int least, int most)
{
	return value < least ? least : value > most ? most : value;
}

// The left half noise, which clips the filters; the right half smooth with a little noise.
static inline void mc_make_source(uint8_t *source, uint32_t *state)
{
	for (int i = 0; i < MC_BYTES; i++) {
		const int x = i % MC_PITCH, y = i / MC_PITCH;
		source[i] = x < MC_PITCH / 2 ? mc_roll(state) : (x * 3 + y * 5) / 16 % 200 + (mc_roll(state) & 7);
	}
}

// Random partitions of size, their vectors up to 16 pixels off; fraction -1 for any, else 4 * my + mx. The source stays
// margin inside the padded frame's edge. Their count.
static inline int mc_make_blocks(McBlock *blocks, int size, int fraction, int margin, uint32_t *state)
{
	int count = 0;
	for (int y = 0; y < MC_HEIGHT; y += size)
		for (int x = 0; x < MC_WIDTH; x += size) {
			const uint32_t r = mc_roll(state);
			McBlock *const b = &blocks[count++];
			b->x = x;
			b->y = y;
			b->sx = mc_limit(x + (int)(r & 31) - 16, margin - MC_PAD, MC_WIDTH + MC_PAD - margin - size);
			b->sy = mc_limit(y + (int)(r >> 5 & 31) - 16, margin - MC_PAD, MC_HEIGHT + MC_PAD - margin - size);
			b->fraction = fraction < 0 ? r >> 10 & 15 : (uint32_t)fraction;
		}
	return count;
}

// Of the picture, without its padding.
static inline uint32_t mc_checksum(const volatile uint32_t *frame)
{
	uint32_t sum = 0;
	for (int y = 0; y < MC_HEIGHT; y++)
		for (int x = 0; x < MC_WIDTH; x += 4)
			sum = (sum << 1 | sum >> 31) + frame[mc_offset(x, y) / 4];
	return sum;
}
