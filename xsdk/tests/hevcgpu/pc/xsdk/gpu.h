// xsdk's calls as xsdk/gpu uses them, on the PC: the shaders are C functions (compute.py's as_c), and what they write shows
// only once it is flushed, so that a pass which needs another's work without a barrier between them comes out wrong. Reads and
// writes have to be of memory allocated here, fetches at whole indices. Dwords have the console's values: of two halves the
// first is the upper one.
#pragma once
#include <immintrin.h>
#include <stdbool.h>
#include <stdint.h>

#include "kernel.h"
#include "shader.h"

struct PcGpu {
	float constants[256][4];
	struct { const uint32_t *words; uint32_t count; } streams[16];
	int faults;
};
extern PcGpu pc_gpu;
void pc_fault(const char *what, double a, double b);
void pc_write(uint32_t address, uint32_t value);
int pc_pending(void);      // writes nobody flushed

enum { XSDK_PRIMITIVE_POINT_LIST = 1, XSDK_BLEND_ONE = 1 };
typedef struct { int color_source, alpha_source; } XsdkBlend;
typedef struct { int nothing; } XsdkBlendState;

volatile uint32_t *xsdk_gpu_alloc(uint32_t bytes);
void xsdk_gpu_free(volatile uint32_t *memory);
uint32_t xsdk_gpu_address(volatile const uint32_t *memory);
volatile uint32_t *xsdk_gpu_reserve(uint32_t dwords);
void xsdk_gpu_invalidate(uint32_t address, uint32_t bytes);
void xsdk_gpu_set_vertex_constants(uint32_t first, const float *values, uint32_t count);
void xsdk_gpu_set_vertices(uint32_t stream, uint32_t address, uint32_t bytes);
void xsdk_gpu_set_shaders(const XsdkShader *vertex, const XsdkShader *pixel);
void xsdk_gpu_draw(uint32_t primitive, uint32_t count);
static inline uint32_t xsdk_gpu_type3(uint32_t opcode, uint32_t dwords) { return opcode + dwords; }
static inline void xsdk_gpu_set_target(int width, int height) { (void)width; (void)height; }
static inline void xsdk_gpu_blend_state(XsdkBlendState *state, const XsdkBlend *blend) { (void)state; (void)blend; }
static inline void xsdk_gpu_set_blend(const XsdkBlendState *state) { (void)state; }
static inline void xsdk_gpu_write_clock(uint32_t address, bool after) { (void)address; (void)after; }
static inline uint32_t xsdk_gpu_fence(void) { return 0; }
static inline bool xsdk_gpu_fence_done(uint32_t fence) { (void)fence; return true; }
static inline uint64_t xsdk_gpu_clock_value(const volatile uint32_t *clock) { (void)clock; return 0; }
static inline int xsdk_gpu_wait(uint32_t fence, uint32_t ms) { (void)fence; (void)ms; return 0; }
static inline void xsdk_shader_free(XsdkShader *shader) { (void)shader; }
#define xsdk_shader_load(shader, code, bytes) ((shader)->microcode = (PcShader)(code), (void)(bytes), 0)

static inline const uint32_t *pc_dwords(PcGpu *e, int stream, __m128 index, int stride, int offset, int count)
{
	static const uint32_t none[4];
	const float i = _mm_cvtss_f32(index);
	const double at = (double)i * stride + offset;
	if (i != (float)(int64_t)i || at < 0 || at + count > e->streams[stream].count) {
		pc_fault("a fetch", stream, at);
		return none;
	}
	return e->streams[stream].words + (uint64_t)at;
}

#define PC_FETCH(name, count, a, b, c, d) \
	static inline __m128 pc_fetch_##name(PcGpu *e, int stream, __m128 index, int stride, int offset, int is_signed) \
	{ const uint32_t *const w = pc_dwords(e, stream, index, stride, offset, count); (void)is_signed; return _mm_setr_ps(a, b, c, d); }
#define PC_HALF(v) (is_signed ? (float)(int16_t)(v) : (float)(uint16_t)(v))
#define PC_BYTE(v) (is_signed ? (float)(int8_t)(v) : (float)(uint8_t)(v))
static inline float pc_float(uint32_t v) { union { uint32_t u; float f; } x = { v }; return x.f; }
PC_FETCH(32, 1, w[0], 0, 0, 1)
PC_FETCH(32_32, 2, w[0], w[1], 0, 1)
PC_FETCH(32_32_32_32, 4, w[0], w[1], w[2], w[3])
PC_FETCH(32_32_FLOAT, 2, pc_float(w[0]), pc_float(w[1]), 0, 1)
PC_FETCH(32_32_32_32_FLOAT, 4, pc_float(w[0]), pc_float(w[1]), pc_float(w[2]), pc_float(w[3]))
PC_FETCH(16_16, 1, PC_HALF(w[0]), PC_HALF(w[0] >> 16), 0, 1)
PC_FETCH(16_16_16_16, 2, PC_HALF(w[0]), PC_HALF(w[0] >> 16), PC_HALF(w[1]), PC_HALF(w[1] >> 16))
PC_FETCH(8_8_8_8, 1, PC_BYTE(w[0]), PC_BYTE(w[0] >> 8), PC_BYTE(w[0] >> 16), PC_BYTE(w[0] >> 24))

#define PC_ONE(test) _mm_and_ps(test, _mm_set1_ps(1))
static inline __m128 pc_negate(__m128 a) { return _mm_xor_ps(a, _mm_set1_ps(-0.0f)); }
// Every result has to be the exact one, so that none depends on how the console's chip rounds, or on what a mad does between its two
// steps. A double holds the exact one of whole numbers and of halves and so on.
static __attribute__((noinline)) __m128 pc_exact(__m128 is, __m128d low, __m128d high)
{
	const __m128d a = _mm_cmpneq_pd(_mm_cvtps_pd(is), low), b = _mm_cmpneq_pd(_mm_cvtps_pd(_mm_movehl_ps(is, is)), high);
	if (_mm_movemask_pd(_mm_or_pd(a, b)))
		pc_fault("a rounded result", _mm_cvtsd_f64(low), _mm_cvtsd_f64(high));
	return is;
}
#define PC_LOW(v) _mm_cvtps_pd(v)
#define PC_HIGH(v) _mm_cvtps_pd(_mm_movehl_ps(v, v))
static __attribute__((noinline)) __m128 pc_add(__m128 a, __m128 b)
{
	return pc_exact(_mm_add_ps(a, b), _mm_add_pd(PC_LOW(a), PC_LOW(b)), _mm_add_pd(PC_HIGH(a), PC_HIGH(b)));
}
static __attribute__((noinline)) __m128 pc_mul(__m128 a, __m128 b)
{
	return pc_exact(_mm_mul_ps(a, b), _mm_mul_pd(PC_LOW(a), PC_LOW(b)), _mm_mul_pd(PC_HIGH(a), PC_HIGH(b)));
}
static __attribute__((noinline)) __m128 pc_mad(__m128 a, __m128 b, __m128 c) { return pc_add(pc_mul(a, b), c); }
static inline __m128 pc_floor(__m128 a) { return _mm_floor_ps(a); }
static inline __m128 pc_frc(__m128 a) { return _mm_sub_ps(a, _mm_floor_ps(a)); }
static inline __m128 pc_min(__m128 a, __m128 b) { return _mm_min_ps(a, b); }
static inline __m128 pc_max(__m128 a, __m128 b) { return _mm_max_ps(a, b); }
static inline __m128 pc_sge(__m128 a, __m128 b) { return PC_ONE(_mm_cmpge_ps(a, b)); }
static inline __m128 pc_sgt(__m128 a, __m128 b) { return PC_ONE(_mm_cmpgt_ps(a, b)); }
static inline __m128 pc_seq(__m128 a, __m128 b) { return PC_ONE(_mm_cmpeq_ps(a, b)); }
static inline __m128 pc_cndgt(__m128 t, __m128 a, __m128 b) { return _mm_blendv_ps(b, a, _mm_cmpgt_ps(t, _mm_setzero_ps())); }
static inline __m128 pc_dp4(__m128 a, __m128 b)
{
	const __m128 m = _mm_mul_ps(a, b), n = _mm_add_ps(m, _mm_movehl_ps(m, m));
	return _mm_set1_ps(_mm_cvtss_f32(_mm_add_ss(n, _mm_shuffle_ps(n, n, 1))));
}
static inline __m128 pc_pack(__m128 a, __m128 b, __m128 c, __m128 d) { return _mm_movelh_ps(_mm_unpacklo_ps(a, b), _mm_unpacklo_ps(c, d)); }
void pc_export(PcGpu *e, __m128 index, __m128 stream, int count, const __m128 *values);
