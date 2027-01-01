// H.264's samples on the graphics chip: from a picture's records (h264_records.h) to a frame of plain rows in memory both
// processors see. Progressive 8-bit 4:2:0 pictures. h264_gpu_draw belongs on the thread that uses the GPU.
#ifndef H264_GPU_H
#define H264_GPU_H
#include <stdbool.h>
#include <stdint.h>

#include <xsdk/shader.h>

#include "h264_lists.h"

enum {
	H264_GPU_RESIDUAL = 1,
	H264_GPU_PREDICT = 2,
	H264_GPU_FILTER = 4,
	H264_GPU_PLACE = 8,
	H264_GPU_ALL = 15,
	// What a linear texture needs: its rows this many bytes apart, or a multiple, and its first at a multiple of this.
	H264_GPU_ROW = 256,
	H264_GPU_PLANE = 4096,
	H264_GPU_CLOCKS = 7,  // start, then after residual, prediction, intra, strengths, filter, output
};

// A picture's records, the processor's. The cells are in the GPU's memory: write them once, in order.
typedef struct {
	H264Head head;
	H264Slice *slices;
	H264Mb *mbs;
	H264Fine *fines;
	H264Cell *cells;
	uint32_t slice_limit, fine_limit;    // how many there is room for: h264_gpu_grow_records
	bool shared;                         // cells
} H264Records;

// What the GPU reads to make a picture from its records, and its times.
typedef struct {
	JxLists lists;
	volatile uint32_t *list_memory, *vectors, *scale, *clocks;
	H264Head scale_of;
	bool scaled;
	int filtered;                        // macroblocks with an edge to filter
	int draws, grown;                    // grown: how often the lists took more memory
	uint32_t fine_limit;                 // behind the macroblocks in vectors
} H264Work;

// What pictures share. Several can be on their way at once, each with its records and its work.
typedef struct {
	int width, height, count;            // macroblocks
	uint32_t luma_pitch, chroma_pitch;   // bytes
	uint32_t luma_first, cb_first, cr_first;  // the first sample of each plane in a frame
	uint32_t frame_bytes, elements;      // elements: of the picture and of the residual

	volatile uint32_t *frames[JX_PICTURES];  // made as they are asked for
	volatile uint32_t *residual, *picture;   // four s16, or four samples, an element: h264_common.py
	uint32_t cell_limit;                      // of a picture's records, or of what they share; one of zeros follows

	volatile uint32_t *tables, *fixed, *parameters, *scratch;
	uint32_t border_count;
	const H264Records *records;               // those of the picture being queued
	H264Work *work;
	XsdkShader *shaders, pixel;
	bool *loaded;
	bool drawn;               // a picture, at least
} H264Gpu;

bool h264_gpu_open(H264Gpu *gpu, int width, int height);
void h264_gpu_close(H264Gpu *gpu);
// The frame's memory, or NULL.
volatile uint32_t *h264_gpu_frame(H264Gpu *gpu, int number);
// cells: what pictures share, cell_limit and one more, or NULL for its own, and then room for all a picture can have.
bool h264_gpu_open_records(const H264Gpu *gpu, H264Records *records, H264Cell *cells);
H264Cell *h264_gpu_alloc_cells(const H264Gpu *gpu);
// Room for more slices and more macroblocks with vectors below 8x8 than there are now. What they hold stays, elsewhere.
bool h264_gpu_grow_records(const H264Gpu *gpu, H264Records *records, bool slices, bool fines);
void h264_gpu_close_records(H264Records *records);
bool h264_gpu_open_work(const H264Gpu *gpu, H264Work *work);
void h264_gpu_close_work(H264Work *work);
// Makes the lists from the records: 0, or why it can't (jx_build), -1 without memory. Only once the GPU is done with the
// work's last picture. Doesn't use the GPU, so any one thread can.
int h264_gpu_prepare(H264Gpu *gpu, H264Work *work, const H264Records *records);
// Queues the stages asked for, pictures in decoding order; the caller waits for a fence, and leaves the records and the
// work alone until then. The frame of head.target gets the picture.
bool h264_gpu_draw(H264Gpu *gpu, H264Work *work, const H264Records *records, int stages);
#endif
