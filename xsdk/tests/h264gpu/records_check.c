// On the PC: a picture's records have to be the same with frame threads as with one thread. Built and run by
// records_check.sh. usage: records_check <pictures> <threads> <runs> <clip>...
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "libavcodec/avcodec.h"
#include "libavcodec/h264_recorder.h"
#include "libavformat/avformat.h"

enum { MOST = 4000, JOBS = 8 };

typedef struct {
	H264Head head;
	H264Slice slices[JX_MAX_SLICES];
	H264Mb *mbs;
	H264Cell *cells;
	H264Fine *fines;
	int order;
} Job;

typedef struct {
	int width, height, begun, ended, errors, kinds[5], cells;
	atomic_int frames;
	uint64_t hash[MOST];
	Job jobs[JOBS], *free[JOBS];
	int free_count;
	pthread_mutex_t lock;
	pthread_cond_t freed;
} Run;

static uint64_t hash_of(uint64_t h, const void *data, size_t bytes)
{
	const uint8_t *const p = data;
	for (size_t i = 0; i < bytes; i++)
		h = (h ^ p[i]) * 1099511628211u;
	return h;
}

static int begin(void *opaque, int width, int height, H264RecorderPicture *p)
{
	Run *const run = opaque;
	const int count = width * height;
	pthread_mutex_lock(&run->lock);
	while (!run->free_count)
		pthread_cond_wait(&run->freed, &run->lock);
	Job *const job = run->free[--run->free_count];
	job->order = run->begun++;
	pthread_mutex_unlock(&run->lock);
	if (!job->mbs || width != run->width || height != run->height) {
		if (job->mbs)
			return -1;
		run->width = width;
		run->height = height;
		job->mbs = malloc(count * sizeof(H264Mb));
		job->cells = malloc(count * JX_CELLS_PER_MB * sizeof(H264Cell));
		job->fines = malloc(count * sizeof(H264Fine));
	}
	p->head = &job->head;
	p->slices = job->slices;
	p->mbs = job->mbs;
	p->cells = job->cells;
	p->fines = job->fines;
	p->cell_limit = count * JX_CELLS_PER_MB;
	p->user = job;
	return 0;
}

static int number(void *opaque, const AVFrame *frame)
{
	(void)opaque;
	return (int)(intptr_t)frame->opaque % 251;
}

static void end(void *opaque, int n, int poc, const AVFrame *frame, const H264RecorderPicture *p)
{
	Run *const run = opaque;
	Job *const job = p->user;
	int kinds[5] = { 0 };
	uint64_t h = 14695981039346656037u;
	(void)frame;
	if (!p->error) {
		h = hash_of(h, &n, sizeof(n));
		h = hash_of(h, &poc, sizeof(poc));
		h = hash_of(h, &job->head, sizeof(job->head));
		h = hash_of(h, job->slices, job->head.slices * sizeof(H264Slice));
		h = hash_of(h, job->mbs, p->next * sizeof(H264Mb));
		h = hash_of(h, job->cells, p->cell_count * sizeof(H264Cell));
		h = hash_of(h, job->fines, job->head.fines * sizeof(H264Fine));
		for (int i = 0; i < p->next; i++)
			kinds[job->mbs[i].kind]++;
	}
	pthread_mutex_lock(&run->lock);
	run->ended++;
	run->errors += p->error != 0;
	run->cells += p->cell_count;
	for (int i = 0; i < 5; i++)
		run->kinds[i] += kinds[i];
	if (job) {
		if (job->order < MOST)
			run->hash[job->order] = h;
		run->free[run->free_count++] = job;
		pthread_cond_signal(&run->freed);
	}
	pthread_mutex_unlock(&run->lock);
}

static int get_buffer(AVCodecContext *c, AVFrame *frame, int flags)
{
	Run *const run = c->opaque;
	const int error = avcodec_default_get_buffer2(c, frame, flags);
	frame->opaque = (void *)(intptr_t)(1 + atomic_fetch_add(&run->frames, 1));
	return error;
}

static double decode(Run *run, const char *path, int limit, int threads)
{
	H264Recorder recorder = { .magic = H264_RECORDER_MAGIC, .begin = begin, .number = number, .end = end, .opaque = run };
	AVFormatContext *format = NULL;
	AVPacket *packet = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();
	struct timespec a, b;
	memset(run, 0, sizeof(*run));
	pthread_mutex_init(&run->lock, NULL);
	pthread_cond_init(&run->freed, NULL);
	for (int i = 0; i < JOBS; i++)
		run->free[run->free_count++] = &run->jobs[i];
	if (avformat_open_input(&format, path, NULL, NULL) < 0 || avformat_find_stream_info(format, NULL) < 0)
		exit(2);
	const int stream = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	AVCodecContext *c = avcodec_alloc_context3(NULL);
	avcodec_parameters_to_context(c, format->streams[stream]->codecpar);
	c->thread_count = threads;
	c->thread_type = FF_THREAD_FRAME;
	c->hwaccel_context = &recorder;
	c->opaque = run;
	c->get_buffer2 = get_buffer;
	if (avcodec_open2(c, avcodec_find_decoder(AV_CODEC_ID_H264), NULL) < 0)
		exit(2);
	clock_gettime(CLOCK_MONOTONIC, &a);
	for (int sent = 0; sent < limit && av_read_frame(format, packet) >= 0;) {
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
	clock_gettime(CLOCK_MONOTONIC, &b);
	avcodec_free_context(&c);
	avformat_close_input(&format);
	av_packet_free(&packet);
	av_frame_free(&frame);
	for (int i = 0; i < JOBS; i++) {
		free(run->jobs[i].mbs);
		free(run->jobs[i].cells);
		free(run->jobs[i].fines);
	}
	return (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
}

int main(int argc, char **argv)
{
	static Run one, more;
	int bad = 0;
	if (argc < 5)
		return 2;
	av_log_set_level(AV_LOG_ERROR);
	for (int k = 4; k < argc; k++) {
		const double alone = decode(&one, argv[k], atoi(argv[1]), 1);
		double together = 0;
		int wrong = 0;
		for (int r = 0; r < atoi(argv[3]); r++) {
			together = decode(&more, argv[k], atoi(argv[1]), atoi(argv[2]));
			wrong += more.begun != one.begun || more.ended != more.begun || memcmp(more.hash, one.hash, sizeof(one.hash)) != 0
				|| more.errors != one.errors;
		}
		const char *const name = strrchr(argv[k], '/') ? strrchr(argv[k], '/') + 1 : argv[k];
		printf("%s: %d pictures, %d errors, macroblocks inter %d, 4x4 %d, 8x8 %d, 16x16 %d, raw %d; %.0f ms, with threads %.0f ms; %d runs differ\n",
			name, one.begun, one.errors, one.kinds[0], one.kinds[1], one.kinds[2], one.kinds[3], one.kinds[4], alone, together, wrong);
		bad += wrong || one.errors || one.begun != one.ended || !one.begun;
	}
	return bad != 0;
}
