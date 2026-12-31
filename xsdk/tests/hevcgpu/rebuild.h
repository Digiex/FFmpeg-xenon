// A picture's samples from its records alone, in plain C and in the order of the graphics chip's passes: what the shaders
// have to come to. Written from the standard (H.265), not from the decoder.
#ifndef HEVC_REBUILD_H
#define HEVC_REBUILD_H
#include "xsdk/gpu/hevc_records.h"

typedef struct {
	int width, height;          // luma's; the others have half of each
	uint16_t *plane[3];         // rows without gaps
} HevcPlanes;

typedef struct {
	const HevcHead *head;
	const HevcSlice *slices;
	const HevcSao (*saos)[3];
	const HevcEdge *edges;
	const HevcUnit *units;
	const HevcTransform *transforms;
	const HevcCell *cells;
	const HevcIntra *intras;
	int unit_count, transform_count, intra_count;
} HevcPicture;

int hevc_planes_open(HevcPlanes *p, int width, int height);
void hevc_planes_close(HevcPlanes *p);
// Called, if set, with the picture as it is after a pass: predicted from others with the residual added, then with the
// intra blocks, then filtered. residual: all of it, rows without gaps.
enum { HEVC_AFTER_MOTION, HEVC_AFTER_INTRA, HEVC_AFTER_FILTER };
extern void (*hevc_rebuild_after)(int stage, const HevcPlanes *now, int16_t *const *residual);
// references: by their numbers in the records. 0, or -1 if one isn't there or there is no memory.
int hevc_rebuild(const HevcPicture *in, HevcPlanes *out, const HevcPlanes *const *references);
#endif
