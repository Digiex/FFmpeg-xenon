// What h264_gpu.c and hevc_gpu.c share: commands that let shaders compute, and loading those.
#ifndef GPU_COMMANDS_H
#define GPU_COMMANDS_H
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include <xsdk/gpu.h>
#include <xsdk/kernel.h>
#include <xsdk/shader.h>

enum {
	PM4_WAIT_REG_MEM = 0x3C,
	PM4_EVENT_WRITE = 0x46,
	CACHE_FLUSH = 6,
	WAIT_UNTIL = 0x05C8,
	COHER_SIZE_HOST = 0x0A2F,
	COHER_BASE_HOST = 0x0A30,
	COHER_STATUS_HOST = 0x0A31,
	COHER_ACTIONS = 0x03000100,
	WAIT_EQUAL = 3,
	WAIT_INTERVAL = 8,
	WAIT_3D_IDLE_CLEAN = 1 << 17,
	PAGE = 4096,
	BYTES4 = 2 << 16 | 6 << 8,    // four bytes an element, whole numbers
	SHORTS4 = 3 << 16 | 26 << 8,  // four s16
	SHORTS2 = 2 << 16 | 25 << 8,  // two
	SWAP_WORDS = 2,
	MOST_POINTS = 65532,          // a draw has 16 bits for them; a multiple of four
};

static inline uint32_t address_of(const volatile void *memory)
{
	return xsdk_gpu_address((volatile const uint32_t *)memory);
}

// What shaders wrote is there for those after it.
static inline void flush(const volatile void *memory, uint32_t bytes)
{
	const uint32_t address = address_of(memory);
	const uint32_t words[] = {
		// Without the wait the flush overtakes the last shaders, and what they write is missing from the next pass.
		WAIT_UNTIL, WAIT_3D_IDLE_CLEAN,
		xsdk_gpu_type3(PM4_EVENT_WRITE, 1), CACHE_FLUSH,
		COHER_STATUS_HOST, COHER_ACTIONS,
		COHER_SIZE_HOST, (bytes + 2 * (PAGE - 1)) & ~(PAGE - 1),
		COHER_BASE_HOST, address & ~(uint32_t)(PAGE - 1),
		xsdk_gpu_type3(PM4_WAIT_REG_MEM, 5), WAIT_EQUAL, COHER_STATUS_HOST, 0, 0x80000000, WAIT_INTERVAL,
		WAIT_UNTIL, WAIT_3D_IDLE_CLEAN,
	};
	volatile uint32_t *const packets = xsdk_gpu_reserve(sizeof(words) / 4);
	for (unsigned i = 0; i < sizeof(words) / 4; i++)
		packets[i] = words[i];
	xsdk_gpu_invalidate(address, bytes);
}

// The GPU's 128 registers a lane stay shared as xsdk shares them, 64 to vertex shaders and 64 to pixel shaders. HEVC's passes took 96
// for each picture and gave them back, which saved half a millisecond a picture at most; what the title drew after that lost whole groups of 64
// vertices on the devkit, and left coloured marks (HEVC.md, "Registers are left alone").

// The memory the shaders write through this constant.
static inline void set_out_at(uint32_t constant, const volatile void *memory, uint32_t format, uint32_t elements)
{
	const union { uint32_t words[4]; float floats[4]; } stream = { { 0x40000000 | address_of(memory) >> 2, 0x4B000000,
		0x4B000000 | format | SWAP_WORDS, 0x4B000000 | elements } };
	xsdk_gpu_set_vertex_constants(constant, stream.floats, 1);
}

static inline void set_stream(uint32_t stream, const volatile void *memory, uint32_t bytes)
{
	xsdk_gpu_set_vertices(stream, address_of(memory), bytes);
}
#endif
