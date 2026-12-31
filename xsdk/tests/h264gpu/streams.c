// Whole pictures: each clip of samples/list.txt is parsed into records, and the graphics chip's picture has to be
// FFmpeg's. Three decoders go side by side: one writes the records, one leaves out the loop filter and one is as ever.
// Each picture is predicted from FFmpeg's own references, so one that is wrong doesn't spoil the next: once from the
// second decoder's, against its picture, without the filter, and once from the third's, with it.
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>

#include <xsdk/gpu.h>
#include <xsdk/kernel.h>
#include <xsdk/log.h>

#include "../../../libavcodec/h264_recorder.h"
#include "test.h"

enum { PLAIN, FILTERED, KINDS, SLOTS = 36, SHOWN = 3 };

typedef struct {
	uint8_t *pictures[SLOTS];
	int poc[SLOTS];
} Oracle;

static H264Gpu gpu;
static H264Records records;
static H264Work work;
static Oracle oracles[KINDS];
static bool opened, stopped;
static int pictures_done, pictures_wrong[KINDS], shown, luma_seen[2][JX_LUMA_KEYS], chroma_seen[2][JX_CHROMA_KEYS], residual_seen[2][JX_RESIDUAL_KINDS],
	level_seen[6], picture_limit;
static bool spoil, chain;  // chain: predicted from the graphics chip's own pictures, not FFmpeg's
static double filtered_total, stage_ms[H264_GPU_CLOCKS], prepare_ms, draws_total, levels_total;

static bool open_gpu(int width, int height)
{
	return h264_gpu_open(&gpu, width, height) && h264_gpu_open_records(&gpu, &records, NULL) && h264_gpu_open_work(&gpu, &work);
}

static void close_gpu(void)
{
	h264_gpu_close_work(&work);
	h264_gpu_close_records(&records);
	h264_gpu_close(&gpu);
}

static uint32_t picture_bytes(void)
{
	return gpu.count * 384;
}

// FFmpeg's frame in the picture's order (h264_common.py), macroblocks whole.
static void keep(void *opaque, int number, int poc, const AVFrame *frame, const H264RecorderPicture *recorded)
{
	Oracle *const o = opaque;
	(void)recorded;
	if (!opened || number < 0 || number >= SLOTS || (!o->pictures[number] && !(o->pictures[number] = malloc(picture_bytes())))) {
		stopped = true;
		return;
	}
	o->poc[number] = poc;
	uint8_t *to = o->pictures[number];
	for (int plane = 0; plane < 3; plane++) {
		const int across = gpu.width * (plane ? 8 : 16);
		for (int y = 0; y < gpu.height * (plane ? 8 : 16); y++, to += across)
			memcpy(to, frame->data[plane] + y * frame->linesize[plane], across);
	}
}

static const uint8_t *row_of(const uint8_t *picture, int plane, int y)
{
	const int luma = gpu.count * 256, chroma = gpu.count * 64;
	return picture + (plane ? luma + (plane - 1) * chroma + y * gpu.width * 8 : y * gpu.width * 16);
}

static uint32_t first_of(int plane)
{
	return plane == 0 ? gpu.luma_first : plane == 1 ? gpu.cb_first : gpu.cr_first;
}

static bool upload(int number, const uint8_t *picture)
{
	volatile uint32_t *const frame = h264_gpu_frame(&gpu, number);
	static uint32_t line[(4096 + 64) / 4];
	if (!frame || !picture)
		return false;
	for (int plane = 0; plane < 3; plane++) {
		const int width = gpu.width * (plane ? 8 : 16), height = gpu.height * (plane ? 8 : 16), pad = plane ? JX_CHROMA_PAD : JX_LUMA_PAD;
		const int pitch = plane ? gpu.chroma_pitch : gpu.luma_pitch;
		for (int y = -pad; y < height + pad; y++) {
			const uint8_t *const row = row_of(picture, plane, y < 0 ? 0 : y >= height ? height - 1 : y);
			memset(line, row[0], pad);
			memcpy((uint8_t *)line + pad, row, width);
			memset((uint8_t *)line + pad + width, row[width - 1], pitch - pad - width);
			volatile uint32_t *const to = frame + ((int)first_of(plane) + y * pitch - pad) / 4;
			for (int i = 0; i < pitch / 4; i++)
				to[i] = line[i];
		}
	}
	__asm__ volatile("sync" ::: "memory");
	xsdk_gpu_invalidate(xsdk_gpu_address(frame), gpu.frame_bytes);
	return true;
}

static void show(const char *what, int plane, int x, int y, int got, int wanted)
{
	const int size = plane ? 8 : 16, at = y / size * gpu.width + x / size;
	const H264Mb *const m = &records.mbs[at];
	xsdk_log_write("  picture %d %s plane %d (%d, %d): %d, wanted %d; macroblock %d (%d, %d) kind %d flags %d modes %d qp %d coded %04X %02X"
		" refs %d %d mv %d,%d %d,%d slice %d", pictures_done, what, plane, x, y, got, wanted, at, at % gpu.width, at / gpu.width, m->kind,
		m->flags, m->modes, m->qp, m->coded, m->coded_c, m->u.ref[0][0], m->u.ref[1][0], m->mv[0][0][0], m->mv[0][0][1], m->mv[1][0][0],
		m->mv[1][0][1], m->slice);
}

// The picture in its own order against FFmpeg's.
static int compare_blocks(const uint8_t *wanted)
{
	static uint32_t own[96];
	const uint8_t *const bytes = (const uint8_t *)own;
	int wrong = 0;
	for (int at = 0; at < gpu.count; at++) {
		const int left = at % gpu.width, top = at / gpu.width;
		int here = 0;
		for (int i = 0; i < 64; i++)
			own[i] = gpu.picture[at * 64 + i];
		for (int i = 0; i < 32; i++)
			own[64 + i] = gpu.picture[(gpu.count + 1) * 64 + at * 32 + i];
		for (int i = 0; i < 384; i++) {
			const int element = i / 4;
			int plane = 0, x, y;
			if (element < 64) {
				x = left * 16 + (element >> 4 & 1) * 8 + (element >> 3 & 1) * 4 + i % 4;
				y = top * 16 + (element >> 5) * 8 + (element & 7);
			} else {
				plane = 1 + (element >> 2 & 1);
				x = left * 8 + (element >> 3 & 1) * 4 + i % 4;
				y = top * 8 + (element >> 4 & 1) * 4 + (element & 3);
			}
			const int want = row_of(wanted, plane, y)[x];
			if (bytes[i] != want) {
				if (!here++ && shown < SHOWN * 4 && wrong < SHOWN)
					show("unfiltered", plane, x, y, bytes[i], want);
			}
		}
		wrong += here != 0;
	}
	return wrong;
}

// The frame with what surrounds it.
static int compare_frame(volatile const uint32_t *frame, const uint8_t *wanted)
{
	static uint32_t line[(4096 + 64) / 4];
	int wrong = 0;
	for (int plane = 0; plane < 3; plane++) {
		const int width = gpu.width * (plane ? 8 : 16), height = gpu.height * (plane ? 8 : 16), pad = plane ? JX_CHROMA_PAD : JX_LUMA_PAD;
		const int pitch = plane ? gpu.chroma_pitch : gpu.luma_pitch;
		for (int y = -pad; y < height + pad; y++) {
			const uint8_t *const row = row_of(wanted, plane, y < 0 ? 0 : y >= height ? height - 1 : y), *const own = (const uint8_t *)line;
			volatile const uint32_t *const from = frame + ((int)first_of(plane) + y * pitch - pad) / 4;
			for (int i = 0; i < pitch / 4; i++)
				line[i] = from[i];
			if (!memcmp(own + pad, row, width) && own[0] == row[0] && own[pad - 1] == row[0] && own[pad + width] == row[width - 1]
				&& own[2 * pad + width - 1] == row[width - 1])
				continue;
			if (!wrong++ && shown < SHOWN * 4) {
				int x = -pad;
				while (x < width + pad - 1 && own[pad + x] == row[x < 0 ? 0 : x >= width ? width - 1 : x])
					x++;
				if (x >= 0 && x < width && y >= 0 && y < height)
					show("finished", plane, x, y, own[pad + x], row[x]);
				else
					xsdk_log_write("  picture %d plane %d: wrong around it at (%d, %d)", pictures_done, plane, x, y);
			}
		}
	}
	return wrong;
}

static bool finish(int stages)
{
	return h264_gpu_draw(&gpu, &work, &records, stages) && NT_SUCCESS(xsdk_gpu_wait(xsdk_gpu_fence(), 600000));
}

static void count_kinds(void)
{
	const JxLists *const l = &work.lists;
	for (int g = 0; g < JX_GROUPS; g++) {
		for (int i = 0; i < l->luma_draw_count[g]; i++)
			luma_seen[g / 2][l->luma_draws[g][i].key]++;
		for (int i = 0; i < l->chroma_draw_count[g]; i++)
			chroma_seen[g / 2][l->chroma_draws[g][i].key]++;
	}
	for (int k = 0; k < JX_RESIDUAL_KINDS; k++)
		residual_seen[records.head.scaling][k] += l->residual_count[k];
	for (int i = 0; i < l->levels; i++)
		for (int k = 0; k < 6; k++)
			level_seen[k] += k < 4 ? l->level[i].luma[k][1] : l->level[i].chroma[k - 4][1];
}

static int begin(void *opaque, int width, int height, H264RecorderPicture *p)
{
	(void)opaque;
	if (width != gpu.width || height != gpu.height)
		return AVERROR_PATCHWELCOME;
	p->head = &records.head;
	p->slices = records.slices;
	p->mbs = records.mbs;
	p->cells = records.cells;
	p->fines = records.fines;
	p->cell_limit = gpu.cell_limit;
	return 0;
}

static void end(void *opaque, int number, int poc, const AVFrame *frame, const H264RecorderPicture *p)
{
	(void)opaque;
	(void)frame;
	if (stopped)
		return;
	const double start = now_ms();
	const int error = p->error ? p->error : h264_gpu_prepare(&gpu, &work, &records);
	prepare_ms += now_ms() - start;
	if (error || number != records.head.target || oracles[PLAIN].poc[number] != poc || oracles[FILTERED].poc[number] != poc) {
		xsdk_log_write("  picture %d: error %d, number %d, order %d against %d and %d", pictures_done, error, number, poc,
			oracles[PLAIN].poc[number], oracles[FILTERED].poc[number]);
		stopped = true;
		return;
	}
	count_kinds();
	for (int kind = chain ? FILTERED : PLAIN; kind < KINDS; kind++) {
		bool good = true;
		for (int i = 0; !chain && i < work.lists.references; i++) {
			const int from = work.lists.pictures[i];
			good = good && from < SLOTS && upload(from, oracles[kind].pictures[from]);
		}
		if (spoil) {
			// One level more in the first cell and one QP less: the comparisons have to see it.
			((volatile uint32_t *)records.cells)[0] += 1 << 24;
			work.lists.filter[5] -= 1;
		}
		if (!good || !finish(kind ? H264_GPU_ALL : H264_GPU_RESIDUAL | H264_GPU_PREDICT)) {
			xsdk_log_write("  picture %d: the GPU or a reference failed", pictures_done);
			stopped = true;
			return;
		}
		const int wrong = kind ? compare_frame(gpu.frames[number], oracles[kind].pictures[number]) : compare_blocks(oracles[kind].pictures[number]);
		if (wrong && shown++ < SHOWN * 4)
			xsdk_log_write("  picture %d, slice type %d, %s: %d %s wrong", pictures_done, records.slices[0].type, kind ? "finished" : "unfiltered",
				wrong, kind ? "rows" : "macroblocks");
		pictures_wrong[kind] += wrong != 0;
	}
	for (int i = 0; i + 1 < H264_GPU_CLOCKS; i++)
		stage_ms[i] += clock_ms(&work, i, i + 1);
	draws_total += work.draws;
	filtered_total += work.filtered;
	levels_total += work.lists.levels;
	pictures_done++;
}

static AVCodecContext *decoder(const AVCodecParameters *from, H264Recorder *recorder, enum AVDiscard no_filter)
{
	AVCodecContext *const c = avcodec_alloc_context3(NULL);
	if (!c || avcodec_parameters_to_context(c, from) < 0)
		return NULL;
	c->thread_count = 1;
	c->hwaccel_context = recorder;
	c->skip_loop_filter = no_filter;
	return avcodec_open2(c, avcodec_find_decoder(AV_CODEC_ID_H264), NULL) < 0 ? NULL : c;
}

static void clip(const char *name, int limit)
{
	static char path[256], text[260];
	H264Recorder keeps[KINDS], recorder = { .magic = H264_RECORDER_MAGIC, .begin = begin, .end = end };
	AVFormatContext *format = NULL;
	AVCodecContext *c[3] = { NULL };
	AVPacket *const packet = av_packet_alloc();
	AVFrame *const frame = av_frame_alloc();
	snprintf(path, sizeof(path), "samples/%s", name);
	memset(oracles, 0, sizeof(oracles));
	memset(pictures_wrong, 0, sizeof(pictures_wrong));
	memset(stage_ms, 0, sizeof(stage_ms));
	filtered_total = prepare_ms = draws_total = levels_total = pictures_done = shown = 0;
	stopped = opened = false;
	picture_limit = limit;
	int stream = -1;
	bool good = packet && frame && avformat_open_input(&format, path, NULL, NULL) >= 0 && avformat_find_stream_info(format, NULL) >= 0
		&& (stream = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0)) >= 0;
	if (good) {
		const AVCodecParameters *const p = format->streams[stream]->codecpar;
		good = opened = open_gpu((p->width + 15) / 16, (p->height + 15) / 16);
		for (int k = 0; k < KINDS; k++)
			keeps[k] = (H264Recorder){ .magic = H264_RECORDER_MAGIC, .samples = 1, .end = keep, .opaque = &oracles[k] };
		good = good && (c[0] = decoder(p, &keeps[PLAIN], AVDISCARD_ALL)) && (c[1] = decoder(p, &keeps[FILTERED], AVDISCARD_DEFAULT))
			&& (c[2] = decoder(p, &recorder, AVDISCARD_DEFAULT));
	}
	while (good && !stopped && pictures_done < limit && av_read_frame(format, packet) >= 0) {
		for (int k = 0; k < 3 && packet->stream_index == stream; k++) {
			(void)avcodec_send_packet(c[k], packet);
			while (avcodec_receive_frame(c[k], frame) >= 0)
				av_frame_unref(frame);
		}
		av_packet_unref(packet);
	}
	const int n = pictures_done ? pictures_done : 1;
	snprintf(text, sizeof(text), "%.60s%s: %d pictures of %dx%d macroblocks, wrong without the filter %d, finished %d%s", name, chain ? " from its own" : "", pictures_done,
		gpu.width, gpu.height, pictures_wrong[PLAIN], pictures_wrong[FILTERED], good ? stopped ? ", stopped" : "" : ", not opened");
	check(good && !stopped && pictures_done && !pictures_wrong[PLAIN] && !pictures_wrong[FILTERED], text);
	xsdk_log_write("| %s | GPU ms: residual %.2f, prediction %.2f, intra %.2f, strengths %.2f, filter %.2f, output %.2f | lists %.2f ms, %.0f draws,"
		" %.0f levels, %.0f macroblocks filtered |", name, stage_ms[0] / n, stage_ms[1] / n, stage_ms[2] / n, stage_ms[3] / n, stage_ms[4] / n, stage_ms[5] / n,
		prepare_ms / n, draws_total / n, levels_total / n, filtered_total / n);
	for (int k = 0; k < 3; k++)
		avcodec_free_context(&c[k]);
	avformat_close_input(&format);
	av_packet_free(&(AVPacket *){ packet });
	av_frame_free(&(AVFrame *){ frame });
	for (int k = 0; k < KINDS; k++)
		for (int i = 0; i < SLOTS; i++)
			free(oracles[k].pictures[i]);
	if (opened)
		close_gpu();
}

static double inside_ms, lists_ms;

static void end_timed(void *opaque, int number, int poc, const AVFrame *frame, const H264RecorderPicture *p)
{
	const double start = now_ms();
	(void)opaque;
	(void)number;
	(void)poc;
	(void)frame;
	if (p->error || h264_gpu_prepare(&gpu, &work, &records))
		stopped = true;
	pictures_done++;
	lists_ms += now_ms() - start;
	inside_ms += now_ms() - start;
}

// The processor's part alone: the bitstream into records, and the lists. Reading the file isn't in it.
static void time_clip(const char *name, int limit)
{
	static char path[256];
	H264Recorder recorder = { .magic = H264_RECORDER_MAGIC, .begin = begin, .end = end_timed };
	AVFormatContext *format = NULL;
	AVCodecContext *c = NULL;
	AVPacket *packet = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();
	int stream = -1;
	double total = 0, longest = 0;
	snprintf(path, sizeof(path), "samples/%s", name);
	lists_ms = pictures_done = 0;
	stopped = opened = false;
	bool good = packet && frame && avformat_open_input(&format, path, NULL, NULL) >= 0 && avformat_find_stream_info(format, NULL) >= 0
		&& (stream = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0)) >= 0;
	if (good) {
		const AVCodecParameters *const p = format->streams[stream]->codecpar;
		good = opened = open_gpu((p->width + 15) / 16, (p->height + 15) / 16);
		good = good && (c = decoder(p, &recorder, AVDISCARD_DEFAULT));
	}
	while (good && !stopped && pictures_done < limit && av_read_frame(format, packet) >= 0) {
		if (packet->stream_index == stream) {
			const double start = now_ms();
			inside_ms = 0;
			(void)avcodec_send_packet(c, packet);
			while (avcodec_receive_frame(c, frame) >= 0)
				av_frame_unref(frame);
			const double here = now_ms() - start - inside_ms;
			total += here;
			longest = here > longest ? here : longest;
		}
		av_packet_unref(packet);
	}
	check(good && !stopped && pictures_done, "the processor's part, timed");
	xsdk_log_write("| %s | %d pictures | bitstream into records %.2f ms, %.2f at most | lists %.2f ms |", name, pictures_done,
		total / (pictures_done ? pictures_done : 1), longest, lists_ms / (pictures_done ? pictures_done : 1));
	avcodec_free_context(&c);
	avformat_close_input(&format);
	av_packet_free(&packet);
	av_frame_free(&frame);
	if (opened)
		close_gpu();
}

static int unseen(const int *seen, int count, const char *what)
{
	int none = 0, first = -1;
	for (int i = 0; i < count; i++)
		if (!seen[i] && !none++)
			first = i;
	if (none)
		xsdk_log_write("  never run: %d of %d %s, %d first", none, count, what, first);
	return none;
}

uint32_t free_kb(void)
{
	MM_QUERY_STATISTICS_RESULT memory = { .size = sizeof(memory) };
	return NT_SUCCESS(MmQueryStatistics(&memory)) ? memory.title.available_pages * 4 : 0;
}

bool streams(void)
{
	char line[200];
	FILE *const list = fopen("samples/list.txt", "r");
	if (!list) {
		xsdk_log_write("no samples/list.txt: no clips");
		return false;
	}
	while (fgets(line, sizeof(line), list)) {
		int limit = 1000;
		xsdk_log_write("free: %u KB", (unsigned)free_kb());
		if (!strncmp(line, "share", 5)) {
			sharing = !sharing;
			xsdk_log_write("another thread draws: %s", sharing ? "yes" : "no");
			continue;
		}
		if (sscanf(line, "registers %d", &h264_gpu_vertex_registers) == 1) {
			xsdk_log_write("vertex shaders' registers: %d", h264_gpu_vertex_registers);
			continue;
		}
		if (!strncmp(line, "spoil", 5)) {
			spoil = true;
			continue;
		}
		char name[160];
		chain = !strncmp(line, "chain ", 6);
		if (chain)
			memmove(line, line + 6, strlen(line + 6) + 1);
		int threads = 4;
		if (sscanf(line, "play %159s %d %d", name, &limit, &threads) >= 1)
			play(name, limit, threads, false);
		else if (sscanf(line, "verify %159s %d %d", name, &limit, &threads) >= 1)
			play(name, limit, threads, true);
		else if (sscanf(line, "time %159s %d", name, &limit) >= 1)
			time_clip(name, limit);
		else if (sscanf(line, "%159s %d", name, &limit) >= 1)
			clip(name, limit);
	}
	(void)fclose(list);
	(void)unseen(luma_seen[0], JX_LUMA_KEYS, "luma shaders of 8x8 blocks");
	(void)unseen(luma_seen[1], 64, "luma shaders of 4x4 blocks, plain");
	(void)unseen(luma_seen[1] + 64 * 2, 64, "luma shaders of 4x4 blocks, with weights or a residual");
	(void)unseen(luma_seen[1] + 64 * 4, 64, "luma shaders of 4x4 blocks, averaged");
	(void)unseen(chroma_seen[0], JX_CHROMA_KEYS, "chroma shaders of 8x8 blocks");
	xsdk_log_write("  chroma of 4x4 blocks: %d %d %d", chroma_seen[1][0], chroma_seen[1][8], chroma_seen[1][16]);
	(void)unseen(residual_seen[0], JX_RESIDUAL_KINDS, "kinds of residual");
	(void)unseen(residual_seen[1], JX_RESIDUAL_KINDS, "kinds of residual with scaling lists");
	(void)unseen(level_seen, 6, "kinds of intra blocks");
	return true;
}
