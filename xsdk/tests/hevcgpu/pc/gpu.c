#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <xsdk/gpu.h>

enum { ARENA = 1 << 29, FIRST = 4096 };

PcGpu pc_gpu;
static uint32_t *arena;
static uint32_t used = FIRST;
static uint32_t ends[4096][2];
static int blocks;
static struct { uint32_t address, value; } *writes;
static uint32_t write_count, write_limit;
static PcShader shader;

void pc_fault(const char *what, double a, double b)
{
	if (pc_gpu.faults++ < 8)
		printf("  the graphics chip: %s out of place: %.2f, %.2f\n", what, a, b);
}

volatile uint32_t *xsdk_gpu_alloc(uint32_t bytes)
{
	if (!arena)
		arena = calloc(1, ARENA);
	bytes = (bytes + 0xFFFF) & ~0xFFFFu;
	for (int i = 0; i < blocks; i++)
		if (ends[i][1] == bytes && !(ends[i][0] & 1)) {
			ends[i][0] |= 1;
			return arena + (ends[i][0] & ~1u) / 4;
		}
	if (used + bytes > ARENA || blocks == 4096)
		return NULL;
	ends[blocks][0] = used | 1;
	ends[blocks++][1] = bytes;
	used += bytes;
	return arena + (used - bytes) / 4;
}

void xsdk_gpu_free(volatile uint32_t *memory)
{
	const uint32_t address = memory ? xsdk_gpu_address(memory) : 0;
	for (int i = 0; i < blocks; i++)
		if (memory && (ends[i][0] & ~1u) == address)
			ends[i][0] &= ~1u;
}

uint32_t xsdk_gpu_address(volatile const uint32_t *memory)
{
	return (uint32_t)((memory - arena) * 4);
}

volatile uint32_t *xsdk_gpu_reserve(uint32_t dwords)
{
	static uint32_t nowhere[256];
	return dwords <= 256 ? nowhere : NULL;
}

void pc_write(uint32_t address, uint32_t value)
{
	if (write_count == write_limit) {
		write_limit = write_limit ? 2 * write_limit : 1 << 20;
		writes = realloc(writes, write_limit * sizeof(*writes));
	}
	writes[write_count].address = address;
	writes[write_count++].value = value;
}

int pc_pending(void)
{
	return write_count;
}

void xsdk_gpu_invalidate(uint32_t address, uint32_t bytes)
{
	uint32_t kept = 0;
	for (uint32_t i = 0; i < write_count; i++)
		if (writes[i].address >= address && writes[i].address < address + bytes)
			arena[writes[i].address / 4] = writes[i].value;
		else
			writes[kept++] = writes[i];
	write_count = kept;
}

void xsdk_gpu_set_vertex_constants(uint32_t first, const float *values, uint32_t count)
{
	memcpy(pc_gpu.constants[first], values, count * 16);
}

void xsdk_gpu_set_vertices(uint32_t stream, uint32_t address, uint32_t bytes)
{
	bytes &= (1 << 26) - 4;         // a stream's size has 24 bits, of dwords
	pc_gpu.streams[stream].words = arena + address / 4;
	pc_gpu.streams[stream].count = bytes / 4;
	if (address + (uint64_t)bytes > used) {
		pc_fault("a stream's end", stream, bytes);
		pc_gpu.streams[stream].count = 0;
	}
}

void xsdk_gpu_set_shaders(const XsdkShader *vertex, const XsdkShader *pixel)
{
	(void)pixel;
	shader = vertex->microcode;
}

void xsdk_gpu_draw(uint32_t primitive, uint32_t count)
{
	(void)primitive;
	for (uint32_t i = count; i-- > 0;)      // no order is promised
		shader(&pc_gpu, i);
}

static uint32_t whole(float v, int is_float_bad)
{
	if (v != (float)(int32_t)v || v < -32768 || v > 65535)
		pc_fault("a value written", v, is_float_bad);
	return (uint32_t)(int32_t)v & 0xFFFF;
}

void pc_export(PcGpu *e, __m128 index, __m128 stream, int count, const __m128 *values)
{
	uint32_t s[4];
	(void)e;
	_mm_storeu_si128((__m128i *)s, _mm_castps_si128(stream));
	const uint32_t base = (s[0] & 0x1FFFFFFF) << 2, elements = s[3] & 0x7FFFFF, dwords = (s[2] >> 8 & 63) == 26 ? 2 : 1;
	const float at = _mm_cvtss_f32(index);
	if (at != (float)(int32_t)at || at < 0 || at + count > elements) {
		pc_fault("a write", at, elements);
		return;
	}
	for (int i = 0; i < count; i++) {
		float v[4];
		_mm_storeu_ps(v, values[i]);
		if ((s[2] >> 8 & 63) == 6) {
			uint32_t bytes = 0;
			for (int k = 0; k < 4; k++) {
				if (v[k] < 0 || v[k] > 255)
					pc_fault("a byte written", v[k], k);
				bytes |= (whole(v[k], 0) & 255) << 8 * k;
			}
			pc_write(base + ((uint32_t)at + i) * 4, bytes);
			continue;
		}
		for (uint32_t k = 0; k < dwords; k++)
			pc_write(base + ((uint32_t)at + i) * dwords * 4 + 4 * k, whole(v[2 * k], 0) | whole(v[2 * k + 1], 1) << 16);
	}
}
