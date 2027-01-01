// On the PC: hevc_gpu.c's passes, with their shaders as C (pc/), on clips' records, against rebuild.c after each pass and
// FFmpeg's own pictures at the end. References are the passes' own frames, borders and all. Built and run by gpu_check.sh.
// usage: [START=600] gpu_check <pictures> <clip>...
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../gpu/hevc_gpu.h"
#include "libavcodec/avcodec.h"
#include "libavcodec/hevc_recorder.h"
#include "libavformat/avformat.h"
#include "rebuild.h"
#include "xsdk/gpu.h"

enum { NUMBERS = 32 };

static struct {
	HevcGpu gpu;
	HevcGpuWork work;
	HevcGpuRecords records;
	HevcPlanes made[NUMBERS];
	bool taken[NUMBERS];
	HevcSlice *slices;
	HevcSao (*saos)[3];
	HevcEdge *edges;
	void *pools[HEVC_POOLS];
	uint32_t limits[HEVC_POOLS];
	int pictures, refused, reasons, errors, wrong, draws, barriers;
	uint64_t dwords;
} t;

static const size_t SIZES[HEVC_POOLS] = { sizeof(HevcUnit), sizeof(HevcTransform), sizeof(HevcCell), sizeof(HevcIntra) };

static void give_back(void *opaque, uint8_t *data)
{
	(void)opaque;
	t.taken[*data] = false;
	free(data);
}

static int get_buffer(AVCodecContext *c, AVFrame *frame, int flags)
{
	const int error = avcodec_default_get_buffer2(c, frame, flags);
	uint8_t *const number = malloc(1);
	for (*number = 0; *number < NUMBERS - 1 && t.taken[*number]; ++*number)
		;
	t.taken[*number] = true;
	frame->opaque_ref = av_buffer_create(number, 1, give_back, NULL, 0);
	return error;
}

static int number(void *opaque, const AVFrame *frame)
{
	(void)opaque;
	return frame->opaque_ref ? *frame->opaque_ref->data : -1;
}

static int begin(void *opaque, HEVCRecorderPicture *p)
{
	const int width = p->head.width, height = p->head.height, blocks = width * height / 16;
	(void)opaque;
	if (!t.edges) {
		const uint32_t limits[HEVC_POOLS] = { blocks, blocks * 3 / 2, blocks * 3 / 2 + 64, blocks * 5 / 4 };
		if (!hevc_gpu_open(&t.gpu, width, height, p->head.bits) || !hevc_gpu_open_work(&t.gpu, &t.work, t.gpu.blocks * 54, t.gpu.blocks * 54))
			exit(3);
		memcpy(t.limits, limits, sizeof(limits));
		for (int i = 0; i < HEVC_POOLS; i++)
			t.pools[i] = malloc(limits[i] * SIZES[i]);
		t.slices = malloc(HEVC_RECORD_SLICES * sizeof(HevcSlice));
		t.saos = malloc((width / 16 + 1) * (height / 16 + 1) * sizeof(*t.saos));
		t.edges = malloc(hevc_recorder_edges(width, height) * sizeof(HevcEdge));
		t.records.cells = xsdk_gpu_alloc(limits[HEVC_POOL_CELLS] * 32);
		t.records.edges = xsdk_gpu_alloc(hevc_recorder_edges(width, height) * 4);
	}
	p->slices = t.slices;
	p->saos = t.saos;
	p->edges = t.edges;
	for (int i = 0; i < HEVC_POOLS; i++)
		p->pools[i] = (HEVCRecorderPool){ t.pools[i], 0, t.limits[i] };
	return 0;
}

static int sample(const volatile uint32_t *memory, uint32_t at)
{
	return memory[at / 2] >> (at & 1 ? 0 : 16) & 0xFFFF;
}

// Whether a place of the plane belongs to a unit, by a map in 4 luma samples.
static uint8_t *by_unit;

static bool same(const char *what, const HevcPlanes *want, bool units_alone, bool frame)
{
	const HevcGpu *const g = &t.gpu;
	const volatile uint32_t *const memory = frame ? g->frames[t.records.lists.head.target] : g->picture;
	if (pc_pending() || pc_gpu.faults) {
		printf("  picture %d, %s: %d writes never flushed, %d faults\n", t.pictures, what, pc_pending(), pc_gpu.faults);
		return false;
	}
	for (int c = 0; c < 3; c++) {
		const int w = g->width >> !!c, h = g->height >> !!c, px = frame ? HX_PAD : 0, py = !frame ? 0 : c ? HX_CHROMA_ROWS : HX_PAD;
		int wrong = 0;
		for (int y = -py; y < h + py; y++)
			for (int x = -px; x < w + px; x++) {
				const int cx = hx_clamp(x, 0, w - 1), cy = hx_clamp(y, 0, h - 1);
				uint32_t at;
				if (units_alone && !by_unit[(cy << !!c >> 2) * (g->width / 4) + (cx << !!c >> 2)])
					continue;
				if (frame)
					at = ((c == 0 ? g->luma_first : c == 1 ? g->cb_first : g->cr_first) + y * (int)(c ? g->chroma_pitch : g->luma_pitch)) / 2 + x;
				else
					at = ((hx_cell(&t.work.lists, c, x / 4, y / 4) & 0xFFFFFF) + y % 4) * 4 + x % 4;
				if (sample(memory, at) != want->plane[c][cy * w + cx] && wrong++ < 3)
					printf("  picture %d, %s, plane %d, %d,%d: %d, not %d\n", t.pictures, what, c, x, y, sample(memory, at), want->plane[c][cy * w + cx]);
			}
		if (wrong) {
			printf("  picture %d, %s, plane %d: %d samples wrong\n", t.pictures, what, c, wrong);
			return false;
		}
	}
	return true;
}

static bool good;

static void after(int stage, const HevcPlanes *now, int16_t *const *residual)
{
	static const char *const names[] = { "predicted", "intra", "filtered" };
	(void)residual;
	if (!good)
		return;
	(void)hevc_gpu_draw(&t.gpu, &t.work, &t.records, HEVC_GPU_PREDICT << stage);
	t.draws += t.work.draws;
	t.barriers += t.work.barriers;
	good = same(names[stage], now, stage == HEVC_AFTER_MOTION, false);
}

static void end(void *opaque, int poc, const AVFrame *frame, const HEVCRecorderPicture *p)
{
	(void)opaque;
	(void)poc;
	if (p->error || t.wrong) {
		t.errors += !!p->error;
		return;
	}
	HxRecords *const r = &t.records.lists;
	const HevcUnit *const units = t.pools[HEVC_POOL_UNITS];
	const uint32_t edges = p->head.edges[0] + p->head.edges[1] + p->head.edges[2] + p->head.edges[3];
	*r = (HxRecords){ p->head, t.slices, (const HevcSao (*)[3])t.saos, units, t.pools[HEVC_POOL_TRANSFORMS], t.pools[HEVC_POOL_INTRAS],
		p->pools[HEVC_POOL_UNITS].count, p->pools[HEVC_POOL_TRANSFORMS].count, p->pools[HEVC_POOL_INTRAS].count };
	// The console's order of the two halves of a dword.
	for (uint32_t i = 0; i < p->pools[HEVC_POOL_CELLS].count * 8; i++) {
		const uint32_t v = ((const uint32_t *)t.pools[HEVC_POOL_CELLS])[i];
		t.records.cells[i] = v << 16 | v >> 16;
	}
	for (uint32_t i = 0; i < edges; i++)
		t.records.edges[i] = t.edges[i];
	t.records.cell_bytes = p->pools[HEVC_POOL_CELLS].count * 32;
	t.records.edge_bytes = edges * 4;
	if (!t.gpu.frames[p->number])
		t.gpu.frames[p->number] = xsdk_gpu_alloc(t.gpu.frame_bytes);
	by_unit = realloc(by_unit, t.gpu.width / 4 * (t.gpu.height / 4));
	memset(by_unit, 0, t.gpu.width / 4 * (t.gpu.height / 4));
	for (uint32_t i = 0; i < r->unit_count; i++)
		for (uint32_t y = 0; y <= (units[i].where >> 24 & 15); y++)
			memset(by_unit + ((units[i].where >> 10 & 1023) + y) * (t.gpu.width / 4) + (units[i].where & 1023), 1, (units[i].where >> 20 & 15) + 1);

	const HevcPicture in = { &p->head, t.slices, r->saos, t.edges, units, r->transforms, t.pools[HEVC_POOL_CELLS], r->intras, r->unit_count, r->transform_count,
		r->intra_count };
	const HevcPlanes *references[256] = { 0 };
	HevcPlanes *const out = &t.made[p->number];
	for (int i = 0; i < NUMBERS; i++)
		references[i] = &t.made[i];
	if (!out->plane[0])
		hevc_planes_open(out, p->head.width, p->head.height);
	const int reason = hevc_gpu_prepare(&t.gpu, &t.work, &t.records);
	good = !reason;
	hevc_rebuild_after = after;
	(void)hevc_rebuild(&in, out, references);
	t.dwords += t.work.lists.used;
	if (reason) {       // as the player would have it, the picture is the processor's; here rebuild.c's
		t.refused++;
		t.reasons |= 1 << reason;
		for (int c = 0; c < 3; c++) {
			const int w = t.gpu.width >> !!c, h = t.gpu.height >> !!c, py = c ? HX_CHROMA_ROWS : HX_PAD;
			for (int y = -py; y < h + py; y++)
				for (int x = -HX_PAD; x < w + HX_PAD; x++) {
					const uint32_t at = ((c == 0 ? t.gpu.luma_first : c == 1 ? t.gpu.cb_first : t.gpu.cr_first) + y * (int)(c ? t.gpu.chroma_pitch : t.gpu.luma_pitch)) / 2 + x;
					volatile uint32_t *const to = &t.gpu.frames[p->number][at / 2];
					const uint32_t v = out->plane[c][hx_clamp(y, 0, h - 1) * w + hx_clamp(x, 0, w - 1)];
					*to = at & 1 ? (*to & 0xFFFF0000) | v : (*to & 0xFFFF) | v << 16;
				}
		}
	}
	else if (good) {
		(void)hevc_gpu_draw(&t.gpu, &t.work, &t.records, HEVC_GPU_PLACE);
		t.draws += t.work.draws;
		t.barriers += t.work.barriers;
		good = same("the frame", out, false, true);
	}
	for (int c = 0; c < 3 && (good || reason); c++)
		for (int y = 0; y < out->height >> !!c && good; y++)
			for (int x = 0; x < out->width >> !!c; x++) {
				const uint8_t *const row = frame->data[c] + y * frame->linesize[c];
				good = good && (p->head.bits > 8 ? ((const uint16_t *)row)[x] : row[x]) == out->plane[c][y * (out->width >> !!c) + x];
			}
	t.wrong += !good && !reason;
	t.pictures++;
}

int main(int argc, char **argv)
{
	int bad = 0;
	av_log_set_level(AV_LOG_ERROR);
	if (argc != 3)
		return 2;
	HEVCRecorder recorder = { .magic = HEVC_RECORDER_MAGIC, .samples = 1, .begin = begin, .number = number, .end = end };
	AVFormatContext *format = NULL;
	AVPacket *const packet = av_packet_alloc();
	AVFrame *const frame = av_frame_alloc();
	if (avformat_open_input(&format, argv[2], NULL, NULL) < 0 || avformat_find_stream_info(format, NULL) < 0)
		return 2;
	const int stream = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	AVCodecContext *c = avcodec_alloc_context3(NULL);
	avcodec_parameters_to_context(c, format->streams[stream]->codecpar);
	c->thread_count = 1;
	c->hwaccel_context = &recorder;
	c->get_buffer2 = get_buffer;
	if (avcodec_open2(c, avcodec_find_decoder(AV_CODEC_ID_HEVC), NULL) < 0)
		return 2;
	if (getenv("START"))        // seconds into the clip
		(void)av_seek_frame(format, -1, atoll(getenv("START")) * AV_TIME_BASE, AVSEEK_FLAG_BACKWARD);
	for (int sent = 0; sent < atoi(argv[1]) && !t.wrong && av_read_frame(format, packet) >= 0;) {
		if (packet->stream_index == stream) {
			sent++;
			(void)avcodec_send_packet(c, packet);
			while (avcodec_receive_frame(c, frame) >= 0)
				av_frame_unref(frame);
		}
		av_packet_unref(packet);
	}
	(void)avcodec_send_packet(c, NULL);
	while (avcodec_receive_frame(c, frame) >= 0)
		av_frame_unref(frame);
	avcodec_free_context(&c);
	if (getenv("SHADERS")) {        // those that ran, by number
		printf("shaders");
		for (int i = 0; i < t.gpu.shader_count; i++)
			if (t.gpu.loaded[i])
				printf(" %d", i);
		printf("\n");
	}
	const int n = t.pictures ? t.pictures : 1;
	bad = t.wrong || t.errors || !t.pictures;
	printf("%s: %s: %d pictures, %d refused (reasons %X), %d errors; a picture: %d draws, %d barriers, %u KB of lists\n", bad ? "FAIL" : "PASS",
		strrchr(argv[2], '/') ? strrchr(argv[2], '/') + 1 : argv[2], t.pictures, t.refused, t.reasons, t.errors, t.draws / n, t.barriers / n,
		(unsigned)(t.dwords / 256 / n));
	return bad;
}
