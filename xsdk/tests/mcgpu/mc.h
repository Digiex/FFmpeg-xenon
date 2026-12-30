#ifndef MC_H
#define MC_H

// A 1080p frame's luma motion compensation as draws of points (mc.c).
#include <stdbool.h>
#include <stdint.h>

#include <xsdk/shader.h>

enum {
	MC_WIDTH = 1920,
	MC_HEIGHT = 1088,
	// Pixels past each edge, which vectors may reach into.
	MC_PAD = 32,
	MC_PITCH = MC_WIDTH + 2 * MC_PAD,
	MC_BYTES = MC_PITCH * (MC_HEIGHT + 2 * MC_PAD),
	MC_FRAMES = 3,
	MC_BINS = 64,
	// Records: one a partition, a frame of 4x4 ones and one of 8x8.
	MC_RECORDS = MC_WIDTH * MC_HEIGHT / 16 * 5 / 4,
};

// A partition: where it goes, the whole pixel it comes from, and 4 * my + mx.
typedef struct {
	int16_t x, y, sx, sy;
	uint32_t fraction;
} McBlock;

typedef struct {
	XsdkShader shaders[MC_BINS], pixel;
	volatile uint32_t *frames[MC_FRAMES];
	volatile float *records;
	volatile uint32_t *clocks;
	int size, used;
	// Each bin's first record and count: a fraction's and an alignment's.
	int first[MC_BINS], count[MC_BINS];
} McGpu;

static inline int mc_offset(int x, int y)
{
	return (y + MC_PAD) * MC_PITCH + x + MC_PAD;
}

bool mc_open(McGpu *gpu);
void mc_load(McGpu *gpu, int frame, const uint8_t *pixels);
void mc_clear(McGpu *gpu, int frame);
// Writes the partitions' records, sorted by shader, from record 0 on or from first on.
void mc_prepare(McGpu *gpu, const McBlock *blocks, int count, int size);
void mc_prepare_after(McGpu *gpu, const McBlock *blocks, int count, int size, int first);
// Queues the draws from frame from to frame to, a target set, then the flush after which either processor may read it.
void mc_draw(McGpu *gpu, int from, int to);

#endif
