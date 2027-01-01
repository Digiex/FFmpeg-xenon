// Whole pictures: each clip of samples/list.txt is decoded by FFmpeg on one thread, which writes the records beside its own
// pictures, and the graphics chip's frame, made from the records and from its own frames before, has to be FFmpeg's, with its
// borders. Lines "play:clip 200", "verify:clip 40" and "abuse:clip 20"
// run play.c, with "threads 5" and "hold 4" before them. A line "extremes 60" runs extremes.c, "wait 5000" has
// the GPU given up after so many milliseconds, "step 1" waits after every draw and names the one that
// never ends; "step 2" also gives hashes of the residual and the picture after each, to hold against another run's (not
// tried yet since the buffers are cleared for it). A frame that isn't is made once more a pass at a time, against rebuild.c, to say which one it was.
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/xsdk.h>

#include <xsdk/gpu.h>
#include <xsdk/kernel.h>
#include <xsdk/log.h>

#include "../../../libavcodec/hevc_recorder.h"
#include "../../gpu/hevc_gpu.h"
#include "../../gpu/commands.h"
#include "play.h"
#include "rebuild.h"

enum { NUMBERS = 24, SHOWN = 8 };

static const size_t SIZES[HEVC_POOLS] = { sizeof(HevcUnit), sizeof(HevcTransform), sizeof(HevcCell), sizeof(HevcIntra) };

static HevcGpu gpu;
static HevcGpuWork work;
static HevcGpuRecords records;
static struct {
	HevcSlice *slices;
	HevcSao (*saos)[3];
	void *pools[HEVC_POOLS];
	uint32_t limits[HEVC_POOLS];
} memory;
static bool taken[NUMBERS], stopped, opened;
static int stepping;
static int longest_ms = 600000;    // Xenia makes shaders meanwhile
static bool gpu_lost;
static int checks, failures, pictures, wrong, refused, reasons, errors, shown;
static double stage_ms[HEVC_GPU_CLOCKS], lists_ms, draws, barriers, list_kb;

static double now_ms(void)
{
	struct timespec now;
	(void)clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec * 1000.0 + now.tv_nsec / 1e6;
}

static void check(bool good, const char *what)
{
	checks++;
	failures += !good;
	xsdk_log_write("%s: %s", good ? "PASS" : "FAIL", what);
}

static void give_back(void *opaque, uint8_t *data)
{
	(void)opaque;
	taken[*data] = false;
	free(data);
}

static int get_buffer(AVCodecContext *c, AVFrame *frame, int flags)
{
	const int error = avcodec_default_get_buffer2(c, frame, flags);
	uint8_t *const number = malloc(1);
	for (*number = 0; *number < NUMBERS - 1 && taken[*number]; ++*number)
		;
	taken[*number] = true;
	frame->opaque_ref = av_buffer_create(number, 1, give_back, NULL, 0);
	return error;
}

static int number_of(void *opaque, const AVFrame *frame)
{
	(void)opaque;
	return frame->opaque_ref ? *frame->opaque_ref->data : -1;
}

static bool open_all(const HevcHead *head)
{
	const int width = head->width, height = head->height, cells = width * height / 16;
	const uint32_t limits[HEVC_POOLS] = { cells, cells * 3 / 2, cells * 3 / 2 + 64, cells * 5 / 4 };
	if (!hevc_gpu_open(&gpu, width, height, head->bits) || !hevc_gpu_open_work(&gpu, &work, gpu.blocks * 54, gpu.blocks * 54))
		return false;
	memcpy(memory.limits, limits, sizeof(limits));
	for (uint32_t i = 0; stepping > 1 && i < gpu.elements * 2; i++)
		gpu.residual[i] = gpu.picture[i] = 0;      // so that hashes begin alike
	records.cell_bytes = limits[HEVC_POOL_CELLS] * 32;
	records.edge_bytes = hevc_recorder_edges(width, height) * 4;
	records.cells = xsdk_gpu_alloc(records.cell_bytes);
	records.edges = xsdk_gpu_alloc(records.edge_bytes);
	bool good = records.cells && records.edges;
	for (int i = 0; i < HEVC_POOLS; i++)
		good = (memory.pools[i] = i == HEVC_POOL_CELLS ? (void *)records.cells : malloc(limits[i] * SIZES[i])) && good;
	memory.slices = malloc(HEVC_RECORD_SLICES * sizeof(HevcSlice));
	memory.saos = malloc((width / 16 + 1) * (height / 16 + 1) * sizeof(*memory.saos));
	return good && memory.slices && memory.saos;
}

int extremes(int rounds, int *blocks, void (*ran)(const HevcGpu *gpu));

static bool ran[256];
static int shader_count;

// Which shaders have run, over the clips.
static void count_shaders(const HevcGpu *g)
{
	shader_count = g->shader_count;
	for (int i = 0; i < shader_count && i < 256; i++)
		ran[i] = ran[i] || g->loaded[i];
}

static void close_all(void)
{
	if (gpu.loaded) {
		count_shaders(&gpu);
	}
	for (int i = 0; i < HEVC_POOLS; i++)
		if (i != HEVC_POOL_CELLS)
			free(memory.pools[i]);
	free(memory.slices);
	free(memory.saos);
	if (records.cells)
		xsdk_gpu_free(records.cells);
	if (records.edges)
		xsdk_gpu_free(records.edges);
	for (int i = 0; i < NUMBERS; i++)
		if (gpu.frames[i])
			xsdk_gpu_free(gpu.frames[i]);
	hevc_gpu_close_work(&work);
	hevc_gpu_close(&gpu);
	memset(&memory, 0, sizeof(memory));
	memset(&records, 0, sizeof(records));
}

static int begin(void *opaque, HEVCRecorderPicture *p)
{
	(void)opaque;
	if (stopped || (!opened && !(opened = open_all(&p->head)))) {
		stopped = true;
		return AVERROR(ENOMEM);
	}
	p->slices = memory.slices;
	p->saos = memory.saos;
	p->edges = (HevcEdge *)records.edges;
	for (int i = 0; i < HEVC_POOLS; i++)
		p->pools[i] = (HEVCRecorderPool){ memory.pools[i], 0, memory.limits[i] };
	return 0;
}

static int width_of(int c) { return gpu.width >> !!c; }
static int height_of(int c) { return gpu.height >> !!c; }
static int rows_of(int c) { return c ? HX_CHROMA_ROWS : HX_PAD; }

static volatile uint32_t *row_of(int number, int c, int y)
{
	const uint32_t first = c == 0 ? gpu.luma_first : c == 1 ? gpu.cb_first : gpu.cr_first;
	return gpu.frames[number] + ((int)first + y * (int)(c ? gpu.chroma_pitch : gpu.luma_pitch) - 2 * HX_PAD) / 4;
}

static uint16_t line[4096 + 64], own[4096 + 64];

// A row of FFmpeg's with what lies beside it.
static int make_line(const AVFrame *frame, int c, int y)
{
	const int width = width_of(c), at = hx_clamp(y, 0, height_of(c) - 1);
	const uint8_t *const row = frame->data[c] + at * frame->linesize[c];
	if (gpu.bits > 8)
		memcpy(line + HX_PAD, row, width * 2);
	else
		for (int x = 0; x < width; x++)
			line[HX_PAD + x] = row[x];
	for (int x = 0; x < HX_PAD; x++) {
		line[x] = line[HX_PAD];
		line[HX_PAD + width + x] = line[HX_PAD + width - 1];
	}
	return width + 2 * HX_PAD;
}

static bool compare(const AVFrame *frame, int number)
{
	int rows = 0;
	for (int c = 0; c < 3; c++)
		for (int y = -rows_of(c); y < height_of(c) + rows_of(c); y++) {
			const int n = make_line(frame, c, y);
			volatile const uint32_t *const from = row_of(number, c, y);
			for (int i = 0; i < n / 2; i++)
				((uint32_t *)own)[i] = from[i];
			if (!memcmp(own, line, n * 2))
				continue;
			if (!rows++ && shown < SHOWN) {
				int x = 0;
				while (own[x] == line[x])
					x++;
				xsdk_log_write("  picture %d, plane %d, %d,%d: %d, not %d", pictures, c, x - HX_PAD, y, own[x], line[x]);
			}
		}
	if (rows && shown++ < SHOWN)
		xsdk_log_write("  picture %d: %d rows wrong", pictures, rows);
	return !rows;
}

static void store(const AVFrame *frame, int number)
{
	for (int c = 0; c < 3; c++)
		for (int y = -rows_of(c); y < height_of(c) + rows_of(c); y++) {
			const int n = make_line(frame, c, y);
			volatile uint32_t *const to = row_of(number, c, y);
			for (int i = 0; i < n / 2; i++)
				to[i] = ((const uint32_t *)line)[i];
		}
	xsdk_gpu_invalidate(xsdk_gpu_address(gpu.frames[number]), gpu.frame_bytes);
}

// The last draws before one that never ends, oldest first.
static int steps;
static int last_steps[16];

static uint32_t hash_of(volatile const uint32_t *from)
{
	uint32_t h = 0;
	for (uint32_t i = 0; i < gpu.elements * 2; i++)
		h = (h ^ from[i]) * 16777619;
	return h;
}

static bool step(int shader)
{
	last_steps[steps++ % 16] = shader;
	if (stepping > 1 && shader >= 0) {
		flush(gpu.picture, gpu.elements * 8);
		flush(gpu.residual, gpu.elements * 8);
	}
	const double start = now_ms();
	const NTSTATUS status = xsdk_gpu_wait(xsdk_gpu_fence(), longest_ms);
	const double ms = now_ms() - start;
	if (ms > 50)
		xsdk_log_write("  picture %d, step %d: shader %d took %.0f ms", pictures, steps, shader, ms);
	if (NT_SUCCESS(status)) {
		if (stepping > 1 && shader >= 0)
			xsdk_log_write("h %d %d %d %08X %08X", pictures, steps, shader, (unsigned)hash_of(gpu.residual), (unsigned)hash_of(gpu.picture));
		return true;
	}
	xsdk_log_write("  picture %d, step %d: the GPU doesn't finish shader %d: 0x%08X", pictures, steps, shader, (unsigned)status);
	for (int i = steps > 16 ? steps - 16 : 0; i < steps; i++)
		xsdk_log_write("    %d", last_steps[i % 16]);
	return false;
}

static bool finish(int stages)
{
	gpu.step = stepping ? step : NULL;
	return hevc_gpu_draw(&gpu, &work, &records, stages) && NT_SUCCESS(xsdk_gpu_wait(xsdk_gpu_fence(), longest_ms));
}

static bool found;

static bool block_right(const HevcPlanes *now, int c, int x0, int y0, int side)
{
	for (int y = y0; y < y0 + side; y++)
		for (int x = x0; x < x0 + side; x++) {
			const uint32_t at = ((hx_cell(&work.lists, c, x / 4, y / 4) & 0xFFFFFF) + y % 4) * 4 + x % 4;
			if ((gpu.picture[at / 2] >> (at & 1 ? 0 : 16) & 0xFFFF) != now->plane[c][y * width_of(c) + x])
				return false;
		}
	return true;
}

// Which of the motion shaders are wrong: of 8x8 blocks alone, by hevc_lists.h's kinds.
static void kinds(const HevcPlanes *now)
{
	static int count[2][2 * HX_MOTION][2];
	const HxLists *const l = &work.lists;
	memset(count, 0, sizeof(count));
	for (int b = 0; b < l->across * l->down; b++) {
		if (!l->owner[b])
			continue;
		const HevcUnit *const u = &records.lists.units[l->owner[b] - 1];
		const int x = b % l->across, y = b / l->across, weighted = hx_rows(l, u) ? HX_MOTION : 0;
		count[0][weighted + hx_motion_kind(u, 0)][block_right(now, 0, 8 * x, 8 * y, 8)]++;
		count[1][weighted + hx_motion_kind(u, 1)][block_right(now, 1, 4 * x, 4 * y, 4) && block_right(now, 2, 4 * x, 4 * y, 4)]++;
	}
	for (int c = 0; c < 2; c++)
		for (int k = 0; k < 2 * HX_MOTION; k++)
			if (count[c][k][0])
				xsdk_log_write("    %s%d%s: %d blocks wrong, %d right", c ? "chroma" : "luma", k % HX_MOTION, k >= HX_MOTION ? "_w" : "", count[c][k][0],
					count[c][k][1]);
}

static void after(int stage, const HevcPlanes *now, int16_t *const *residual)
{
	static const char *const names[] = { "prediction", "intra", "the loop filter" };
	int count = 0;
	(void)residual;
	if (found || !finish(HEVC_GPU_PREDICT << stage))
		return;
	// Where there is intra nothing is right before that pass, but the units are.
	const int across = gpu.width / 4;
	uint8_t *const by_unit = calloc(across * (gpu.height / 4), 1);
	for (uint32_t i = 0; i < records.lists.unit_count; i++) {
		const uint32_t w = records.lists.units[i].where;
		for (uint32_t y = 0; y <= (w >> 24 & 15); y++)
			memset(by_unit + ((w >> 10 & 1023) + y) * across + (w & 1023), 1, (w >> 20 & 15) + 1);
	}
	for (int c = 0; c < 3; c++)
		for (int y = 0; y < height_of(c); y++)
			for (int x = 0; x < width_of(c); x++) {
				if (stage == HEVC_AFTER_MOTION && !by_unit[(y << !!c >> 2) * across + (x << !!c >> 2)])
					continue;
				const uint32_t at = ((hx_cell(&work.lists, c, x / 4, y / 4) & 0xFFFFFF) + y % 4) * 4 + x % 4;
				const int got = gpu.picture[at / 2] >> (at & 1 ? 0 : 16) & 0xFFFF, want = now->plane[c][y * width_of(c) + x];
				if (got != want && count++ < 6)
					xsdk_log_write("    after %s: plane %d, %d,%d: %d, not %d", names[stage], c, x, y, got, want);
			}
	xsdk_log_write("    after %s: %d samples wrong", names[stage], count);
	found = count;
	if (stage == HEVC_AFTER_MOTION && count)
		kinds(now);
	free(by_unit);
}

static void diagnose(const HEVCRecorderPicture *p)
{
	const HxRecords *const r = &records.lists;
	HevcPlanes made[NUMBERS] = { { 0 } }, out;
	const HevcPlanes *references[256] = { 0 };
	HevcEdge *const edges = malloc(records.edge_bytes);
	HevcCell *const cells = malloc(p->pools[HEVC_POOL_CELLS].count * 32 + 32);
	hevc_planes_open(&out, gpu.width, gpu.height);
	for (uint32_t i = 0; i < r->unit_count; i++)
		for (int list = 0; list < 2; list++) {
			const int n = r->units[i].ref[list];
			if (n >= NUMBERS || made[n].plane[0] || hevc_planes_open(&made[n], gpu.width, gpu.height))
				continue;
			references[n] = &made[n];
			for (int c = 0; c < 3; c++)
				for (int y = 0; y < height_of(c); y++) {
					volatile const uint32_t *const from = row_of(n, c, y) + HX_PAD / 2;
					for (int x = 0; x < width_of(c); x++)
						made[n].plane[c][y * width_of(c) + x] = from[x / 2] >> (x & 1 ? 0 : 16);
				}
		}
	for (uint32_t i = 0; i < records.edge_bytes / 4; i++)
		edges[i] = records.edges[i];
	for (uint32_t i = 0; i < p->pools[HEVC_POOL_CELLS].count * 8; i++)
		((uint32_t *)cells)[i] = records.cells[i];
	const HevcPicture in = { &r->head, r->slices, r->saos, edges, r->units, r->transforms, cells, r->intras, r->unit_count, r->transform_count, r->intra_count };
	found = false;
	hevc_rebuild_after = after;
	(void)hevc_rebuild(&in, &out, references);
	hevc_rebuild_after = NULL;
	if (!found)
		xsdk_log_write("    on its way into the frame, then");
	for (int i = 0; i < NUMBERS; i++)
		hevc_planes_close(&made[i]);
	hevc_planes_close(&out);
	free(edges);
	free(cells);
}

static void end(void *opaque, int poc, const AVFrame *frame, const HEVCRecorderPicture *p)
{
	(void)opaque;
	(void)poc;
	if (stopped)
		return;
	if (p->error) {
		errors++;
		return;
	}
	if (!gpu.frames[p->number] && !(gpu.frames[p->number] = xsdk_gpu_alloc(gpu.frame_bytes))) {
		xsdk_log_write("  no memory for frame %d", p->number);
		stopped = true;
		return;
	}
	records.lists = (HxRecords){ p->head, memory.slices, (const HevcSao (*)[3])memory.saos, memory.pools[HEVC_POOL_UNITS], memory.pools[HEVC_POOL_TRANSFORMS],
		memory.pools[HEVC_POOL_INTRAS], p->pools[HEVC_POOL_UNITS].count, p->pools[HEVC_POOL_TRANSFORMS].count, p->pools[HEVC_POOL_INTRAS].count };
	const double start = now_ms();
	const int reason = hevc_gpu_prepare(&gpu, &work, &records);
	lists_ms += now_ms() - start;
	if (reason) {
		refused++;
		reasons |= 1 << reason;
		store(frame, p->number);
	} else if (!finish(HEVC_GPU_ALL)) {
		xsdk_log_write("  picture %d: the GPU failed", pictures);
		gpu_lost = true;
		stopped = true;
	} else {
		for (int i = 0; i + 1 < HEVC_GPU_CLOCKS; i++)
			stage_ms[i] += (xsdk_gpu_clock_value(work.clocks + 4 * i + 4) - xsdk_gpu_clock_value(work.clocks + 4 * i)) / 498750.0;
		draws += work.draws;
		barriers += work.barriers;
		list_kb += work.lists.used / 256.0;
		if (!compare(frame, p->number)) {
			if (!wrong++)
				diagnose(p);
			store(frame, p->number);        // so that it doesn't spoil those after it
		}
	}
	pictures++;
}

static void clip(const char *name, int limit)
{
	static char path[256], text[260];
	HEVCRecorder recorder = { .magic = HEVC_RECORDER_MAGIC, .samples = 1, .begin = begin, .number = number_of, .end = end };
	AVFormatContext *format = NULL;
	AVCodecContext *c = NULL;
	AVPacket *packet = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();
	int stream = -1;
	snprintf(path, sizeof(path), "samples/%s", name);
	memset(stage_ms, 0, sizeof(stage_ms));
	lists_ms = draws = barriers = list_kb = 0;
	pictures = wrong = refused = reasons = errors = shown = 0;
	stopped = opened = false;
	bool good = packet && frame && avformat_open_input(&format, path, NULL, NULL) >= 0 && avformat_find_stream_info(format, NULL) >= 0
		&& (stream = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0)) >= 0 && (c = avcodec_alloc_context3(NULL))
		&& avcodec_parameters_to_context(c, format->streams[stream]->codecpar) >= 0;
	if (good) {
		c->thread_count = 1;
		c->hwaccel_context = &recorder;
		c->get_buffer2 = get_buffer;
		good = avcodec_open2(c, avcodec_find_decoder(AV_CODEC_ID_HEVC), NULL) >= 0;
	}
	for (int sent = 0; good && !stopped && sent < limit && av_read_frame(format, packet) >= 0;) {
		if (packet->stream_index == stream) {
			sent++;
			(void)avcodec_send_packet(c, packet);
			while (avcodec_receive_frame(c, frame) >= 0)
				av_frame_unref(frame);
		}
		av_packet_unref(packet);
	}
	if (good) {
		(void)avcodec_send_packet(c, NULL);
		while (avcodec_receive_frame(c, frame) >= 0)
			av_frame_unref(frame);
	}
	const int n = pictures > refused ? pictures - refused : 1;
	snprintf(text, sizeof(text), "%.60s: %d pictures of %dx%d, %d bits, %d wrong, %d refused (reasons %X), %d errors%s", name, pictures, gpu.width, gpu.height,
		gpu.bits, wrong, refused, reasons, errors, good ? stopped ? ", stopped" : "" : ", not opened");
	check(good && !stopped && pictures && !wrong && !errors, text);
	xsdk_log_write("| %s | GPU ms: columns %.2f, prediction %.2f, residual %.2f, intra %.2f, filter %.2f, output %.2f | lists %.2f ms, %.0f KB, %.0f draws, %.0f barriers |",
		name, stage_ms[0] / n, stage_ms[1] / n, stage_ms[2] / n, stage_ms[3] / n, stage_ms[4] / n, stage_ms[5] / n, lists_ms / (pictures ? pictures : 1), list_kb / n,
		draws / n, barriers / n);
	avcodec_free_context(&c);
	avformat_close_input(&format);
	av_packet_free(&packet);
	av_frame_free(&frame);
	close_all();
}

int main(void)
{
	char name[128];
	int limit, threads = 5;
	if (!NT_SUCCESS(xsdk_gpu_open())) {
		check(false, "the GPU");
		return 1;
	}
	FILE *const list = fopen("samples/list.txt", "r");
	while (list && fscanf(list, "%127s %d", name, &limit) == 2) {
		if (!strcmp(name, "wait")) {
			longest_ms = limit;
			continue;
		}
		if (!strcmp(name, "step")) {
			stepping = limit;
			continue;
		}
		if (!strcmp(name, "threads")) {
			threads = limit;
			continue;
		}
		if (!strcmp(name, "hold")) {
			play_hold = limit;
			continue;
		}
		xsdk_log_write("%s", name);
		const char *const colon = strchr(name, ':');
		if (colon) {
			static char path[160], how[400];
			snprintf(path, sizeof(path), "samples/%s", colon + 1);
			av_xsdk_set_hardware_threads(threads > 5 ? 0x3F : threads > 1 ? 0x1F : 0x01);        // the queue's thread has the sixth, or shares it
			const bool good = name[0] == 'a' ? abuse(path, limit, threads, how, sizeof(how)) : play(path, limit, threads, name[0] == 'v', how, sizeof(how));
			check(good, how);
			continue;
		}
		if (strcmp(name, "extremes")) {
			clip(name, limit);
			if (gpu_lost)
				break;
			continue;
		}
		char text[128];
		int blocks;
		const int bad = extremes(limit, &blocks, count_shaders);
		snprintf(text, sizeof(text), "extremes: %d rounds, %d blocks, %d samples wrong", limit, blocks, bad);
		check(!bad, text);
	}
	int never = 0, at = 0;
	static char text[1024];
	for (int i = 0; i < shader_count; i++)
		if (!ran[i] && ++never)
			at += snprintf(text + at, sizeof(text) - at, " %d", i);
	xsdk_log_write("%d of %d shaders never run:%s", never, shader_count, text);
	xsdk_log_write("hevcgpu: %d checks, %d failures", checks, failures);
	(void)xsdk_gpu_close();
	return failures || !checks;
}
