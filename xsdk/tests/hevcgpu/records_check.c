// On the PC: pictures made from HEVC's records alone have to be FFmpeg's own, and the records the same with frame threads
// as with one, and with and without the samples made beside them. Built and run by records_check.sh.
// usage: [NO_FILTER=1] [START=600] [DAMAGE=1] records_check <pictures> <threads> <runs> <clip>...
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "libavcodec/avcodec.h"
#include "libavcodec/hevc_recorder.h"
#include "libavformat/avformat.h"
#include "libavutil/pixdesc.h"
#include "rebuild.h"

enum { MOST = 4000, JOBS = 10, NUMBERS = 251 };

typedef struct {
	HevcSlice slices[HEVC_RECORD_SLICES];
	HevcSao (*saos)[3];
	HevcEdge *edges;
	void *pools[HEVC_POOLS];
	int order;
} Job;

typedef struct {
	bool rebuild;
	int width, height, begun, ended, errors, first_error, wrong, first_wrong;
	int whole_intra, intra_levels, intra_blocks;    // pictures without units, sums of theirs
	int levels[MOST], small, two_small;             // units below 8x8, and those of them from two pictures
	uint64_t records[HEVC_POOLS], edges, bytes, most_bytes;
	atomic_int frames;
	uint64_t hash[MOST];
	Job jobs[JOBS], *free[JOBS];
	int free_count;
	HevcPlanes made[NUMBERS];
	pthread_mutex_t lock;
	pthread_cond_t freed;
} Run;

static const size_t SIZES[HEVC_POOLS] = { sizeof(HevcUnit), sizeof(HevcTransform), sizeof(HevcCell), sizeof(HevcIntra) };

static uint64_t hash_of(uint64_t h, const void *data, size_t bytes)
{
	const uint8_t *const p = data;
	for (size_t i = 0; i < bytes; i++)
		h = (h ^ p[i]) * 1099511628211u;
	return h;
}

static int begin(void *opaque, HEVCRecorderPicture *p)
{
	Run *const run = opaque;
	const int width = p->head.width, height = p->head.height, blocks = width * height / 16;
	const int limits[HEVC_POOLS] = { blocks, blocks * 3 / 2, blocks * 3 / 2 + 64, blocks * 5 / 4 };
	pthread_mutex_lock(&run->lock);
	while (!run->free_count)
		pthread_cond_wait(&run->freed, &run->lock);
	Job *const job = run->free[--run->free_count];
	job->order = run->begun++;
	pthread_mutex_unlock(&run->lock);
	if (job->edges && (width != run->width || height != run->height))
		exit(3);
	run->width = width;
	run->height = height;
	if (!job->edges) {
		job->edges = malloc(hevc_recorder_edges(width, height) * sizeof(HevcEdge));
		job->saos = malloc((width / 16 + 1) * (height / 16 + 1) * sizeof(*job->saos));
		for (int i = 0; i < HEVC_POOLS; i++)
			job->pools[i] = malloc(limits[i] * SIZES[i]);
	}
	p->slices = job->slices;
	p->saos = job->saos;
	p->edges = job->edges;
	for (int i = 0; i < HEVC_POOLS; i++)
		p->pools[i] = (HEVCRecorderPool){ job->pools[i], 0, limits[i] };
	p->user = job;
	return 0;
}

static int number(void *opaque, const AVFrame *frame)
{
	(void)opaque;
	return frame->opaque ? (int)(intptr_t)frame->opaque % NUMBERS : -1;
}

static bool same(const HEVCRecorderPicture *p, const HevcPlanes *made, const AVFrame *frame, int order)
{
	for (int c = 0; c < 3; c++)
		for (int y = 0; y < made->height >> !!c; y++)
			for (int x = 0; x < made->width >> !!c; x++) {
				const uint8_t *const row = frame->data[c] + y * frame->linesize[c];
				const int want = p->head.bits > 8 ? ((const uint16_t *)row)[x] : row[x], got = made->plane[c][y * (made->width >> !!c) + x];
				if (want != got) {
					printf("  picture %d, plane %d, %d,%d: %d, not %d\n", order, c, x, y, got, want);
					return false;
				}
			}
	return true;
}

static void end(void *opaque, int poc, const AVFrame *frame, const HEVCRecorderPicture *p)
{
	Run *const run = opaque;
	Job *const job = p->user;
	uint64_t h = 14695981039346656037u, bytes = 0;
	int small = 0, two_small = 0;
	bool good = true;
	const int edges = p->head.edges[0] + p->head.edges[1] + p->head.edges[2] + p->head.edges[3];
	if (!p->error) {
		const int ctb = 1 << p->head.log2_ctb, blocks = ((p->head.width + ctb - 1) / ctb) * ((p->head.height + ctb - 1) / ctb);
		h = hash_of(h, &poc, sizeof(poc));
		h = hash_of(h, &p->head, sizeof(p->head));
		h = hash_of(h, job->slices, p->head.slices * sizeof(HevcSlice));
		h = hash_of(h, job->saos, blocks * sizeof(*job->saos));
		h = hash_of(h, job->edges, edges * sizeof(HevcEdge));
		bytes = edges * sizeof(HevcEdge) + blocks * sizeof(*job->saos);
		for (int i = 0; i < HEVC_POOLS; i++) {
			h = hash_of(h, job->pools[i], p->pools[i].count * SIZES[i]);
			bytes += p->pools[i].count * SIZES[i];
		}
		const HevcUnit *const units = job->pools[HEVC_POOL_UNITS];
		for (uint32_t i = 0; i < p->pools[HEVC_POOL_UNITS].count; i++)
			if (!(units[i].where >> 20 & 15) || !(units[i].where >> 24 & 15)) {
				small++;
				two_small += units[i].ref[0] != HEVC_NO_PICTURE && units[i].ref[1] != HEVC_NO_PICTURE;
			}
		if (run->rebuild) {     // on one thread, so the references are there
			const HevcPicture in = { &p->head, job->slices, (const HevcSao (*)[3])job->saos, job->edges, units, job->pools[HEVC_POOL_TRANSFORMS],
				job->pools[HEVC_POOL_CELLS], job->pools[HEVC_POOL_INTRAS], p->pools[HEVC_POOL_UNITS].count, p->pools[HEVC_POOL_TRANSFORMS].count,
				p->pools[HEVC_POOL_INTRAS].count };
			const HevcPlanes *references[256] = { 0 };
			HevcPlanes *const out = &run->made[p->number];
			for (int i = 0; i < NUMBERS; i++)
				references[i] = &run->made[i];
			hevc_planes_close(&run->made[(p->number + 40) % NUMBERS]);      // long gone
			if (!out->plane[0])
				hevc_planes_open(out, p->head.width, p->head.height);
			good = hevc_rebuild(&in, out, references) == 0 && same(p, out, frame, job->order);
		}
	}
	pthread_mutex_lock(&run->lock);
	run->ended++;
	if (p->error) {
		run->errors++;
		run->first_error = run->first_error ? run->first_error : p->error;
	}
	if (!good)
		run->wrong++;
	if (job) {
		if (job->order < MOST) {
			run->hash[job->order] = h;
			run->levels[job->order] = p->head.levels;
		}
		for (int i = 0; i < HEVC_POOLS; i++)
			run->records[i] += p->pools[i].count;
		if (!p->error && !p->pools[HEVC_POOL_UNITS].count) {
			run->whole_intra++;
			run->intra_levels += p->head.levels;
			run->intra_blocks += p->pools[HEVC_POOL_INTRAS].count;
		}
		run->edges += edges;
		run->bytes += bytes;
		run->most_bytes = bytes > run->most_bytes ? bytes : run->most_bytes;
		run->small += small;
		run->two_small += two_small;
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

static double decode(Run *run, const char *path, int limit, int threads, bool rebuild)
{
	HEVCRecorder recorder = { .magic = HEVC_RECORDER_MAGIC, .samples = rebuild, .begin = begin, .number = number, .end = end, .opaque = run };
	AVFormatContext *format = NULL;
	AVPacket *packet = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();
	struct timespec a, b;
	const bool damage = getenv("DAMAGE");
	memset(run, 0, sizeof(*run));
	run->rebuild = rebuild;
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
	if (getenv("NO_FILTER"))
		c->skip_loop_filter = AVDISCARD_ALL;
	if (avcodec_open2(c, avcodec_find_decoder(AV_CODEC_ID_HEVC), NULL) < 0)
		exit(2);
	if (getenv("START"))        // seconds into the clip
		(void)av_seek_frame(format, -1, atoll(getenv("START")) * AV_TIME_BASE, AVSEEK_FLAG_BACKWARD);
	clock_gettime(CLOCK_MONOTONIC, &a);
	for (int sent = 0; sent < limit && av_read_frame(format, packet) >= 0;) {
		if (packet->stream_index == stream) {
			sent++;
			if (damage && sent % 3 == 0)            // the same ones every time
				for (int i = 0; i < 4; i++)
					packet->data[(sent * 7919u + i * 104729u) % packet->size] ^= 1 << (sent + i) % 8;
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
	for (int i = 0; i < NUMBERS; i++)
		hevc_planes_close(&run->made[i]);
	for (int i = 0; i < JOBS; i++) {
		free(run->jobs[i].saos);
		free(run->jobs[i].edges);
		for (int k = 0; k < HEVC_POOLS; k++)
			free(run->jobs[i].pools[k]);
	}
	return (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6;
}

static int compare(const void *a, const void *b)
{
	return *(const int *)a - *(const int *)b;
}

int main(int argc, char **argv)
{
	static Run whole, one, more;
	int bad = 0;
	if (argc < 5)
		return 2;
	av_log_set_level(AV_LOG_ERROR);
	for (int k = 4; k < argc; k++) {
		const int limit = atoi(argv[1]);
		const bool damage = getenv("DAMAGE");
		(void)decode(&whole, argv[k], limit, 1, true);
		const double alone = decode(&one, argv[k], limit, 1, false);
		double together = 0;
		int differ = memcmp(whole.hash, one.hash, sizeof(one.hash)) != 0;
		for (int r = 0; r < atoi(argv[3]); r++) {
			together = decode(&more, argv[k], limit, atoi(argv[2]), false);
			differ += more.begun != one.begun || more.ended != one.ended || memcmp(more.hash, one.hash, sizeof(one.hash)) != 0 || more.errors != one.errors;
		}
		const char *const name = strrchr(argv[k], '/') ? strrchr(argv[k], '/') + 1 : argv[k];
		const int n = one.begun ? one.begun : 1, kept = n < MOST ? n : MOST;
		qsort(one.levels, kept, sizeof(int), compare);
		printf("%s: %d pictures, %d errors%s%s, %d not FFmpeg's, %d runs differ; %.0f ms, with threads %.0f ms\n", name, one.begun, one.errors,
			one.errors ? ": " : "", one.errors ? av_err2str(one.first_error) : "", whole.wrong, differ, alone, together);
		printf("  a picture: %.0f units (%.0f below 8x8, %.0f of them from two), %.0f transforms, %.0f cells, %.0f intra, %.0f edges, %.0f KB, at most %.0f; "
			"levels %d at the 95th percentile, %d at most; %d intra pictures: %d blocks, %d levels\n", (double)one.records[0] / n, (double)one.small / n, (double)one.two_small / n,
			(double)one.records[1] / n, (double)one.records[2] / n, (double)one.records[3] / n, (double)one.edges / n, one.bytes / 1024.0 / n,
			one.most_bytes / 1024.0, one.levels[kept * 95 / 100 < kept ? kept * 95 / 100 : kept - 1], one.levels[kept - 1], one.whole_intra,
			one.whole_intra ? one.intra_blocks / one.whole_intra : 0, one.whole_intra ? one.intra_levels / one.whole_intra : 0);
		fflush(stdout);
		// Damaged: every picture still has to end, and none has a right look.
		bad += damage ? one.ended < one.begun || more.ended < more.begun : differ || whole.wrong || one.errors || one.begun != one.ended || !one.begun;
	}
	return bad != 0;
}
