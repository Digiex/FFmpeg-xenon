// A clip decoded as a player would, by h264_queue: FFmpeg's frame threads, the queue's thread and the GPU at once.
// `play`: how fast, after the bitstream alone and all of FFmpeg's own decoding, for comparison. `verify`: every frame against FFmpeg's own, in the order they are shown.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/xsdk.h>

#include <xsdk/log.h>

#include "../../gpu/h264_queue.h"
#include "test.h"

enum { MOST_PACKETS = 2000 };

static H264Queue queue;
static AVPacket *packets[MOST_PACKETS];

// The time the bitstream alone takes: records written over one another, by as many threads.
static H264Records scratch[H264_QUEUE_PICTURES];
static unsigned scratch_next;
static int scratch_cells;

static int begin_scratch(void *opaque, int width, int height, H264RecorderPicture *p)
{
	const H264Records *const r = &scratch[scratch_next++ % H264_QUEUE_PICTURES];
	(void)opaque;
	(void)width;
	(void)height;
	p->head = (H264Head *)&r->head;
	p->slices = r->slices;
	p->mbs = r->mbs;
	p->fines = r->fines;
	p->cells = r->cells;
	p->cell_limit = scratch_cells;
	return 0;
}

static void end_scratch(void *opaque, int number, int poc, const AVFrame *frame, const H264RecorderPicture *p)
{
	(void)number;
	(void)poc;
	(void)frame;
	if (p->error)
		*(volatile int *)opaque = p->error;
}

static AVCodecContext *context_for(const AVCodecParameters *from, int threads)
{
	AVCodecContext *const c = avcodec_alloc_context3(NULL);
	if (!c || avcodec_parameters_to_context(c, from) < 0)
		return NULL;
	c->thread_count = threads;
	c->thread_type = FF_THREAD_FRAME;
	return c;
}

static int rows_wrong(const AVFrame *a, const AVFrame *b)
{
	static uint32_t line[4096 / 4];
	int wrong = 0;
	for (int plane = 0; plane < 3; plane++) {
		const int width = plane ? (b->width + 1) / 2 : b->width, height = plane ? (b->height + 1) / 2 : b->height;
		for (int y = 0; y < height; y++) {
			const volatile uint32_t *const from = (const volatile uint32_t *)(a->data[plane] + y * a->linesize[plane]);
			for (int i = 0; i < (width + 3) / 4; i++)
				line[i] = from[i];
			wrong += memcmp(line, b->data[plane] + y * b->linesize[plane], width) != 0;
		}
	}
	return wrong;
}

// Decodes the packets; *shown: frames given back. With the queue each is waited for, and with own compared.
static double decode(AVCodecContext *c, AVCodecContext *own, int count, bool queued, int *shown, int *wrong)
{
	static AVFrame *wanted[256];  // FFmpeg's own come sooner
	unsigned first = 0, last = 0;
	AVFrame *const frame = av_frame_alloc();
	const double start = now_ms();
	for (int i = 0; i <= count; i++) {
		const AVPacket *const packet = i < count ? packets[i] : NULL;
		(void)avcodec_send_packet(c, packet);
		if (own)
			(void)avcodec_send_packet(own, packet);
		for (AVFrame *more; own && last - first < 256 && (more = av_frame_alloc());) {
			if (avcodec_receive_frame(own, more) < 0) {
				av_frame_free(&more);
				break;
			}
			wanted[last++ % 256] = more;
		}
		while (avcodec_receive_frame(c, frame) >= 0) {
			if (queued && h264_queue_wait(&queue, frame))
				++*wrong;
			else if (own) {
				AVFrame *next = first != last ? wanted[first++ % 256] : NULL;
				const int rows = !next || next->pts != frame->pts ? -1 : rows_wrong(frame, next);
				if (rows && ++*wrong < 4)
					xsdk_log_write("  frame %d: %d rows wrong", *shown, rows);
				av_frame_free(&next);
			}
			++*shown;
			av_frame_unref(frame);
		}
	}
	const double ms = now_ms() - start;
	av_frame_free(&(AVFrame *){ frame });
	while (first != last)
		av_frame_free(&wanted[first++ % 256]);
	return ms;
}

void play(const char *name, int limit, int threads, bool verify)
{
	static char path[256], text[300];
	const H264QueueOptions options = { .pictures = threads + 4, .hardware_thread = 5 };
	const AVCodec *const decoder = avcodec_find_decoder(AV_CODEC_ID_H264);
	AVFormatContext *format = NULL;
	AVCodecContext *c = NULL, *own = NULL;
	int stream = -1, count = 0, shown = 0, wrong = 0, parsed = 0;
	double parse_ms = 0, own_ms = 0, ms = 0;
	bool good = false;
	AVPacket *packet = av_packet_alloc();
	snprintf(path, sizeof(path), "samples/%s", name);
	if (!packet || avformat_open_input(&format, path, NULL, NULL) < 0 || avformat_find_stream_info(format, NULL) < 0
		|| (stream = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0)) < 0)
		goto done;
	const AVCodecParameters *const p = format->streams[stream]->codecpar;
	while (count < limit && count < MOST_PACKETS && av_read_frame(format, packet) >= 0) {
		if (packet->stream_index == stream && !(packets[count++] = av_packet_clone(packet)))
			goto done;
		av_packet_unref(packet);
	}
	if (threads > 1)
		av_xsdk_set_hardware_threads(0x1F);  // the queue's thread has the sixth
	if (!h264_queue_open(&queue, (p->width + 15) / 16, (p->height + 15) / 16, &options))
		goto done;
	if (!verify) {
		// The bitstream alone, with the same threads.
		int error = 0;
		H264Recorder recorder = { .magic = H264_RECORDER_MAGIC, .begin = begin_scratch, .end = end_scratch, .opaque = &error };
		scratch_cells = queue.gpu.cell_limit;
		for (int i = 0; i < H264_QUEUE_PICTURES; i++)
			scratch[i] = queue.jobs[i % options.pictures].records;
		if (!(c = context_for(p, threads)))
			goto done;
		c->hwaccel_context = &recorder;
		if (avcodec_open2(c, decoder, NULL) < 0)
			goto done;
		parse_ms = decode(c, NULL, count, false, &parsed, &wrong);
		avcodec_free_context(&c);
		wrong += error != 0;
		// And FFmpeg's own decoding.
		int frames = 0;
		if (!(c = context_for(p, threads)) || avcodec_open2(c, decoder, NULL) < 0)
			goto done;
		own_ms = decode(c, NULL, count, false, &frames, &wrong) / (frames ? frames : 1);
		avcodec_free_context(&c);
	}
	if (!(c = context_for(p, threads)))
		goto done;
	h264_queue_attach(&queue, c);
	if (avcodec_open2(c, decoder, NULL) < 0 || (verify && (!(own = context_for(p, 1)) || avcodec_open2(own, decoder, NULL) < 0)))
		goto done;
	ms = decode(c, own, count, true, &shown, &wrong);
	good = !wrong && shown == count && !queue.errors;
done:
	avcodec_free_context(&c);
	avcodec_free_context(&own);
	const double n = shown ? shown : 1;
	snprintf(text, sizeof(text), "%.60s, %d threads%s: %d frames of %d, %d wrong, %d errors", name, threads, verify ? ", against FFmpeg" : " at once",
		shown, count, wrong, queue.errors);
	check(good, text);
	if (!verify && shown)
		xsdk_log_write("| %s | %d threads | %.1f pictures a second, %.2f ms each | the bitstream alone %.2f ms | lists %.2f, commands %.2f, the GPU %.2f,"
			" the queue's thread idle %.2f ms | FFmpeg's own decoding %.2f ms |", name, threads, shown * 1000 / ms, ms / n, parse_ms / (parsed ? parsed : 1), queue.list_ms / n,
			queue.send_ms / n, queue.gpu_ms / n, queue.wait_ms / n, own_ms);
	h264_queue_close(&queue);
	for (int i = 0; i < count; i++)
		av_packet_free(&packets[i]);
	av_packet_free(&packet);
	avformat_close_input(&format);
}
