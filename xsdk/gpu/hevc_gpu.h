// HEVC's samples on the graphics chip: from a picture's records (hevc_records.h) to a frame of plain rows of 16-bit samples in
// memory both processors see. 4:2:0 of 8 to 12 bits. hevc_gpu_draw belongs on the thread that uses the GPU.
#ifndef HEVC_GPU_H
#define HEVC_GPU_H
#include <stdbool.h>
#include <stdint.h>

#include <xsdk/shader.h>

#include "hevc_lists.h"

enum {
	HEVC_GPU_PREDICT = 1,    // from other pictures, with the residual
	HEVC_GPU_INTRA = 2,
	HEVC_GPU_FILTER = 4,
	HEVC_GPU_PLACE = 8,
	HEVC_GPU_ALL = 15,
	HEVC_GPU_ROW = 256,      // what a linear texture needs, as h264_gpu.h has it
	HEVC_GPU_PLANE = 4096,
	HEVC_GPU_BEYOND = 64,    // bytes after a frame that a picture with show reads and doesn't use
	HEVC_GPU_NUMBERS = 255,
	HEVC_GPU_REACH = (1 << 26) - 4,  // a stream's most, its size having 24 bits, of dwords: a picture's references lie within
	HEVC_GPU_CLOCKS = 7,     // start, then after the columns, prediction, residual, intra, filter, output
};

// A picture's records. The cells and edges are in the GPU's memory: write them once, in order.
typedef struct {
	HxRecords lists;
	volatile uint32_t *cells, *edges;
	uint32_t cell_bytes, edge_bytes;
} HevcGpuRecords;

// What the GPU reads to make a picture from its records, and its times.
typedef struct {
	HxLists lists;
	volatile uint32_t *memory, *weights, *saos, *clocks;
	uint32_t memory_dwords, most_dwords, sao_bytes, references, reference_bytes;  // where their stream begins
	int draws, barriers, grown;          // grown: how often the lists took more memory
} HevcGpuWork;

// A picture for the screen, of 8 bits: three planes with borders of HX_PAD samples for luma and HX_CHROMA_ROWS for chroma on all
// sides, each a linear texture. Bytes from its start.
typedef struct {
	uint32_t bytes, luma_pitch, chroma_pitch, planes[3];
	int luma_rows, chroma_rows;
} HevcGpuShown;

// What pictures share. Several can be on their way at once, each with its records and its work.
typedef struct {
	int width, height, bits;             // samples, whole blocks of 8x8
	int across, down, blocks;
	uint32_t luma_pitch, chroma_pitch, luma_first, cb_first, cr_first;  // bytes
	uint32_t frame_bytes, elements;      // elements: of the picture and of the residual
	volatile uint32_t *frames[HEVC_GPU_NUMBERS];    // the caller's: frame_bytes each, at a multiple of HEVC_GPU_PLANE
	volatile uint32_t *residual, *picture, *taps, *borders;
	uint32_t border_count;
	HevcGpuShown shown;
	volatile uint32_t *show;             // the caller's: where the next picture drawn goes with 8 bits too, shown.bytes, or NULL
	volatile uint32_t *grid;
	uint32_t grid_counts[2];             // of luma, of chroma
	HevcGpuWork *work;
	const HevcGpuRecords *records;
	XsdkShader *shaders, pixel;
	bool *loaded, drawn;                 // loaded: the shaders that have been needed
	int shader_count;
	// To find a draw the GPU doesn't finish: called after each draw, with its shader, and each barrier, with -1. false: no more
	// commands, and the picture fails. NULL.
	bool (*step)(int shader);
	bool stopped;
} HevcGpu;

// The bytes of a row of a plane so many samples wide.
uint32_t hevc_gpu_pitch(int width);
bool hevc_gpu_open(HevcGpu *gpu, int width, int height, int bits);
void hevc_gpu_close(HevcGpu *gpu);
// list_dwords: room for the lists at first; a picture that needs more gets it, up to most_dwords. 54 a block of 8x8 is always enough.
bool hevc_gpu_open_work(const HevcGpu *gpu, HevcGpuWork *work, uint32_t list_dwords, uint32_t most_dwords);
void hevc_gpu_close_work(HevcGpuWork *work);
// Makes the lists from the records: 0, or why it can't (hevc_lists.h's HX_*). Only once the GPU is done with the work's last
// picture; the frames of the picture and its references have to be set. Doesn't use the GPU, so any thread can, several at once
// with a work each.
int hevc_gpu_prepare(const HevcGpu *gpu, HevcGpuWork *work, const HevcGpuRecords *records);
// Queues the stages asked for, pictures in decoding order; the caller waits for a fence, and leaves the records and the work
// alone until then. The frame of head.target gets the picture.
bool hevc_gpu_draw(HevcGpu *gpu, HevcGpuWork *work, const HevcGpuRecords *records, int stages);
#endif
