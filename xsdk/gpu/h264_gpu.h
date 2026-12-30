// H.264's samples on the graphics chip: from a picture's records (h264_records.h) to a frame of plain rows in memory both
// processors see. Progressive 8-bit 4:2:0 pictures. One thread at a time, the one that uses the GPU.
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
	H264_GPU_CLOCKS = 7,  // start, then after residual, prediction, intra, strengths, filter, output
};

typedef struct {
	int width, height, count;            // macroblocks
	uint32_t luma_pitch, chroma_pitch;   // bytes
	uint32_t luma_first, cb_first, cr_first;  // the first sample of each plane in a frame
	uint32_t frame_bytes, elements;      // elements: of the picture and of the residual

	// The processor's: a picture's records. The cells are in the GPU's memory: write them once, in order.
	H264Head head;
	H264Slice *slices;
	H264Mb *mbs;
	H264Fine *fines;
	H264Cell *cells;
	uint32_t cell_limit;

	volatile uint32_t *frames[JX_PICTURES];  // made as they are asked for
	volatile uint32_t *residual, *picture;   // four s16, or four samples, an element: h264_common.py
	JxLists lists;
	int draws;

	volatile uint32_t *list_memory, *vectors, *scale, *tables, *fixed, *parameters, *diagonals, *clocks;
	H264Head scale_of;
	bool scaled;
	uint32_t border_count, *order, *diagonal_first;  // order: the macroblocks by diagonals
	int filtered;                             // of the picture prepared last, macroblocks with an edge to filter
	XsdkShader *shaders, pixel;
	bool *loaded;
} H264Gpu;

bool h264_gpu_open(H264Gpu *gpu, int width, int height);
void h264_gpu_close(H264Gpu *gpu);
// The frame's memory, or NULL.
volatile uint32_t *h264_gpu_frame(H264Gpu *gpu, int number);
// Makes the lists from the records: 0, or why it can't (jx_build), -1 without memory. Only once the GPU is done with the last ones.
int h264_gpu_prepare(H264Gpu *gpu);
// Queues the stages asked for; the caller waits for a fence. The frame of head.target gets the picture.
bool h264_gpu_draw(H264Gpu *gpu, int stages);
#endif
