// Runs on the PC: whether lists that begin too small and grow are those with room for everything, word for word, and records
// that grow as they're made hold the same. Built with -DJX_SMALL_START by records_check.sh.
//
//   lists_check <pictures> <clip>...
#include <pthread.h>
#include <stdio.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>

#include "libavcodec/h264_recorder.h"
#include "xsdk/gpu/h264_lists.h"

typedef struct {
	H264Head head;
	H264Slice *slices;
	H264Mb *mbs;
	H264Cell *cells;
	H264Fine *fines;
} Picture;

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static JxLists full, small;
static void *full_memory, *small_memory;
static int count, pictures, wrong, refused, list_growths, record_growths;
static unsigned fines;

static int begin(void *opaque, int width, int height, H264RecorderPicture *p)
{
	(void)opaque;
	Picture *const q = calloc(1, sizeof(*q));
	pthread_mutex_lock(&mutex);
	if (!count) {
		count = width * height;
		if (!jx_attach(&full, width, height, 2048, 1024, count * JX_CELLS_PER_MB) || !jx_attach(&small, width, height, 2048, 1024, count * JX_CELLS_PER_MB))
			abort();
		full.t4b_room = count * JX_T4B_WORDS;
		full.luma_room = count * JX_LUMA_WORDS;
		full.chroma_room = count * JX_CHROMA_WORDS;
		jx_place(&full, full_memory = malloc(jx_list_bytes(&full)));
		jx_place(&small, small_memory = malloc(jx_list_bytes(&small)));
	}
	pthread_mutex_unlock(&mutex);
	p->head = &q->head;
	p->slices = q->slices = malloc((p->slice_limit = JX_SLICES_START) * sizeof(H264Slice));
	p->mbs = q->mbs = calloc(count, sizeof(H264Mb));
	p->cells = q->cells = malloc((size_t)count * JX_CELLS_PER_MB * sizeof(H264Cell));
	p->fines = q->fines = malloc((p->fine_limit = 1) * sizeof(H264Fine));
	p->cell_limit = count * JX_CELLS_PER_MB;
	p->user = q;
	return 0;
}

static int grow(void *opaque, H264RecorderPicture *p, int more_fines)
{
	(void)opaque;
	Picture *const q = p->user;
	if (more_fines)
		p->fines = q->fines = realloc(q->fines, (p->fine_limit *= 2) * sizeof(H264Fine));
	else
		p->slices = q->slices = realloc(q->slices, (p->slice_limit *= 2) * sizeof(H264Slice));
	__atomic_fetch_add(&record_growths, 1, __ATOMIC_RELAXED);
	return p->fines && p->slices ? 0 : AVERROR(ENOMEM);
}

static bool same(const uint32_t *a, const uint32_t *b, size_t words)
{
	return !memcmp(a, b, words * 4);
}

// What the GPU is given, from where it is given.
static bool compare(const JxLists *a, const JxLists *b)
{
	static const uint8_t words[JX_RESIDUAL_KINDS] = { 2, 2, 2, 3, 2, 2, 2, 4 };
	const uint32_t *const from[2][JX_RESIDUAL_KINDS] = { { a->t4a, a->t4a, a->t4b, a->t4b, a->t8, a->t8, a->c4, a->c4 },
		{ b->t4a, b->t4a, b->t4b, b->t4b, b->t8, b->t8, b->c4, b->c4 } };
	uint32_t luma = 0, chroma = 0, intra = 0, intra_chroma = 0;
	bool good = a->levels == b->levels && a->inter_count == b->inter_count && a->weight_count == b->weight_count;
	for (int k = 0; k < JX_RESIDUAL_KINDS; k++)
		good = good && a->residual_count[k] == b->residual_count[k] && same(from[0][k] + a->residual_first[k] * words[k],
			from[1][k] + b->residual_first[k] * words[k], a->residual_count[k] * words[k]);
	for (int g = 0; g < JX_GROUPS && good; g++) {
		good = a->luma_draw_count[g] == b->luma_draw_count[g] && a->chroma_draw_count[g] == b->chroma_draw_count[g]
			&& !memcmp(a->luma_draws[g], b->luma_draws[g], a->luma_draw_count[g] * sizeof(JxDraw))
			&& !memcmp(a->chroma_draws[g], b->chroma_draws[g], a->chroma_draw_count[g] * sizeof(JxDraw));
		luma += 2 * a->luma_item_count[g];
		chroma += (g / 2 ? 7 : 3) * a->chroma_item_count[g];
	}
	for (int i = 0; i < a->levels && good; i++) {
		good = !memcmp(&a->level[i], &b->level[i], sizeof(JxLevel));
		for (int k = 0; k < 4; k++)
			intra += 2 * a->level[i].luma[k][1];
		for (int k = 0; k < 2; k++)
			intra_chroma += 2 * a->level[i].chroma[k][1];
	}
	return good && same(a->luma, b->luma, luma) && same(a->chroma, b->chroma, chroma) && same(a->intra, b->intra, intra)
		&& same(a->intra_chroma, b->intra_chroma, intra_chroma) && same(a->filter, b->filter, count * JX_FILTER_WORDS)
		&& !memcmp(a->weights, b->weights, a->weight_count * 48) && !memcmp(a->quiet, b->quiet, count * sizeof(bool));
}

static void end(void *opaque, int number, int poc, const AVFrame *frame, const H264RecorderPicture *p)
{
	(void)opaque;
	(void)number;
	(void)poc;
	(void)frame;
	Picture *const q = p->user;
	pthread_mutex_lock(&mutex);
	if (!q || p->error) {
		refused++;
	} else {
		// Only inter macroblocks have theirs written.
		memset(full.weight_of, 0, count * 8);
		const int error = jx_build(&full, &q->head, q->slices, q->mbs, q->fines);
		int other;
		while ((other = jx_build(&small, &q->head, q->slices, q->mbs, q->fines)) == JX_FULL) {
			free(small_memory);
			jx_place(&small, small_memory = malloc(jx_list_bytes(&small)));
			list_growths++;
		}
		bool good = error == other && (error || compare(&full, &small));
		for (int i = 0; i < count && good && !error; i++)
			good = q->mbs[i].kind || !memcmp(full.weight_of + 4 * i, small.weight_of + 4 * i, 8);
		wrong += !good;
		fines += q->head.fines;
		pictures++;
	}
	pthread_mutex_unlock(&mutex);
	if (q) {
		free(q->slices);
		free(q->mbs);
		free(q->cells);
		free(q->fines);
		free(q);
	}
}

int main(int argc, char **argv)
{
	bool good = argc > 2;
	for (int i = 2; i < argc; i++) {
		H264Recorder recorder = { .magic = H264_RECORDER_MAGIC, .begin = begin, .grow = grow, .end = end };
		AVFormatContext *format = NULL;
		const AVCodec *codec = NULL;
		if (avformat_open_input(&format, argv[i], NULL, NULL) < 0 || avformat_find_stream_info(format, NULL) < 0)
			return 1;
		const int stream = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
		AVCodecContext *c = avcodec_alloc_context3(codec);
		avcodec_parameters_to_context(c, format->streams[stream]->codecpar);
		c->thread_count = 4;
		c->thread_type = FF_THREAD_FRAME;
		c->hwaccel_context = &recorder;
		if (avcodec_open2(c, codec, NULL) < 0)
			return 1;
		AVPacket *packet = av_packet_alloc();
		AVFrame *frame = av_frame_alloc();
		for (int n = atoi(argv[1]); n && av_read_frame(format, packet) >= 0; av_packet_unref(packet))
			if (packet->stream_index == stream) {
				n--;
				(void)avcodec_send_packet(c, packet);
				while (avcodec_receive_frame(c, frame) >= 0)
					av_frame_unref(frame);
			}
		(void)avcodec_send_packet(c, NULL);
		while (avcodec_receive_frame(c, frame) >= 0)
			av_frame_unref(frame);
		avcodec_free_context(&c);
		av_frame_free(&frame);
		av_packet_free(&packet);
		avformat_close_input(&format);
		const bool right = pictures && !wrong && !refused;
		printf("%s: clip %d: %d pictures, %d wrong, %d refused; the lists grew %d times, the records %d; %.1f%% of macroblocks with vectors below 8x8\n",
			right ? "PASS" : "FAIL", i - 1, pictures, wrong, refused, list_growths, record_growths, pictures ? 100.0 * fines / pictures / count : 0);
		good = good && right;
		if (count) {
			jx_detach(&full);
			jx_detach(&small);
			free(full_memory);
			free(small_memory);
		}
		count = pictures = wrong = refused = list_growths = record_growths = fines = 0;
	}
	return !good;
}
