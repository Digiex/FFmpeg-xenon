// A clip decoded as a player would, by hevc_queue: FFmpeg's frame threads, the queue's thread and the GPU at once, and as many
// frames held as the queue lets a player. On the PC too (play_check.sh).
// `play`: how fast, after the bitstream alone and all of FFmpeg's own decoding. `verify`: every frame against FFmpeg's own, in the
// order they are shown. `abuse`: seeks with pictures on their way, damaged packets, and frames kept past the end.
#include "play.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>

#include <xsdk/gpu.h>
#include <xsdk/kernel.h>
#include <xsdk/log.h>
#include <xsdk/thread.h>

#include "../../gpu/hevc_queue.h"

enum { MOST_PACKETS = 2000, WANTED = 256 };

int play_hold = 4, play_frames = HEVC_QUEUE_FRAMES, play_pause;
static bool parse_only, expect_refusal;

static HevcQueue queue;
static AVPacket *packets[MOST_PACKETS];
static int packet_count, closed_count;
static AVFrame *held[HEVC_QUEUE_FRAMES];
static pthread_t late;
static bool is_late;
static unsigned held_first, held_last;

static double now_ms(void)
{
	struct timespec now;
	(void)clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec * 1000.0 + now.tv_nsec / 1e6;
}

static void closed(void *opaque)
{
	(void)opaque;
	__atomic_add_fetch(&closed_count, 1, __ATOMIC_SEQ_CST);
}

// As a player that was paused and lets go of what it shows only after it waits for the next.
static void *let_go_late(void *frame)
{
	(void)xsdk_thread_sleep(play_pause * 1000 + 1000);
	av_frame_free(&(AVFrame *){ frame });
	return NULL;
}

static void stand_still(AVFrame **frame)
{
	if (pthread_create(&late, NULL, let_go_late, *frame))
		return;
	is_late = true;
	*frame = NULL;
	(void)xsdk_thread_sleep(play_pause * 1000);
}

static bool open_queue(int threads)
{
	const HevcQueueOptions options = { .pictures = threads + 2, .hardware_thread = 5, .frames = play_frames, .closed = closed };
	return hevc_queue_open(&queue, &options);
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

static int shown_wrong;

static int rows_wrong(const AVFrame *a, const AVFrame *b)
{
	static uint8_t line[4096 + 64], own[4096 + 64];
	const int bits = queue.bits, half = bits > 8 ? 1 << (bits - 9) : 0;
	HevcQueuePlane planes[3];
	int wrong = 0;
	if (!hevc_queue_owns(&queue, a, planes))
		return -2;
	for (int c = 0; c < 3; c++) {
		const int width = c ? (b->width + 1) / 2 : b->width, height = c ? (b->height + 1) / 2 : b->height;
		for (int y = 0; y < height; y++) {
			const volatile uint32_t *const from = planes[c].memory + (planes[c].above + y) * (planes[c].pitch / 4);
			const uint8_t *const row = b->data[c] + y * b->linesize[c];
			for (int x = 0; x < width; x++) {
				const int at = planes[c].left + x, v = bits > 8 ? (((const uint16_t *)row)[x] + half) >> (bits - 8) : row[x];
				own[x] = from[at / 4] >> 8 * (3 - at % 4);
				line[x] = v > 255 ? 255 : v;
			}
			if (!memcmp(line, own, width))
				continue;
			if (!wrong++ && shown_wrong++ < 4) {
				int x = 0;
				while (line[x] == own[x])
					x++;
				xsdk_log_write("  plane %d, %d,%d: %d, not %d", c, x, y, own[x], line[x]);
			}
		}
	}
	return wrong;
}

static void let_go(unsigned keep)
{
	while (held_last - held_first > keep)
		av_frame_free(&held[held_first++ % HEVC_QUEUE_FRAMES]);
}

typedef struct {
	int shown, wrong, failed, own;      // own: FFmpeg's, which leaves some out where a clip starts within a stream
} Result;

// Decodes packets first to last. With the queue each frame is waited for, held as long as may be, and compared with own's.
static double decode(AVCodecContext *c, AVCodecContext *own, int first_packet, int last_packet, bool queued, bool drain, Result *r)
{
	static AVFrame *wanted[WANTED];     // FFmpeg's own come sooner
	unsigned first = 0, last = 0;
	const double start = now_ms();
	for (int i = first_packet; i < last_packet + drain; i++) {
		const AVPacket *const packet = i < last_packet ? packets[i] : NULL;
		(void)avcodec_send_packet(c, packet);
		if (own)
			(void)avcodec_send_packet(own, packet);
		for (AVFrame *more; own && last - first < WANTED && (more = av_frame_alloc());) {
			if (avcodec_receive_frame(own, more) < 0) {
				av_frame_free(&more);
				break;
			}
			wanted[last++ % WANTED] = more;
			r->own++;
		}
		for (AVFrame *frame; (frame = av_frame_alloc());) {
			if (avcodec_receive_frame(c, frame) < 0) {
				av_frame_free(&frame);
				break;
			}
			if (!queued) {
				av_frame_free(&frame);
				r->shown++;
				continue;
			}
			const int error = hevc_queue_wait(&queue, frame);
			r->failed += error != 0;
			if (own) {
				while (first != last && wanted[first % WANTED]->pts < frame->pts)
					av_frame_free(&wanted[first++ % WANTED]);
				AVFrame *next = first != last ? wanted[first++ % WANTED] : NULL;
				const int rows = error ? 0 : !next || next->pts != frame->pts ? -1 : rows_wrong(frame, next);
				if (rows && ++r->wrong < 4)
					xsdk_log_write("  frame %d: %d rows wrong", r->shown, rows);
				av_frame_free(&next);
			}
			r->shown++;
			held[held_last++ % HEVC_QUEUE_FRAMES] = frame;
			if (play_pause && r->shown == 10)
				stand_still(&held[held_first++ % HEVC_QUEUE_FRAMES]);
			let_go(play_hold - 1);  // the next one waited for makes it all
		}
	}
	if (is_late)
		(void)pthread_join(late, NULL);
	is_late = false;
	if (drain)
		let_go(0);
	const double ms = now_ms() - start;
	while (first != last)
		av_frame_free(&wanted[first++ % WANTED]);
	return ms;
}

static bool load(const char *path, int limit, AVFormatContext **format, const AVCodecParameters **p)
{
	AVPacket *packet = av_packet_alloc();
	int stream = -1;
	bool good = packet && avformat_open_input(format, path, NULL, NULL) >= 0 && avformat_find_stream_info(*format, NULL) >= 0
		&& (stream = av_find_best_stream(*format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0)) >= 0;
	packet_count = 0;
	while (good && packet_count < limit && packet_count < MOST_PACKETS && av_read_frame(*format, packet) >= 0) {
		if (packet->stream_index == stream)
			good = (packets[packet_count++] = av_packet_clone(packet));
		av_packet_unref(packet);
	}
	if (good)
		*p = (*format)->streams[stream]->codecpar;
	av_packet_free(&packet);
	return good;
}

// A player's heap doesn't show what the queue takes from the system.
static void close_queue(void)
{
	hevc_queue_close(&queue);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
	MM_QUERY_STATISTICS_RESULT statistics = { .size = sizeof(statistics) };
	if (NT_SUCCESS(MmQueryStatistics(&statistics)))
		xsdk_log_write("  closed: %u KB free", (unsigned)statistics.title.available_pages * 4);
#endif
}

static void unload(AVFormatContext **format)
{
	for (int i = 0; i < packet_count; i++)
		av_packet_free(&packets[i]);
	packet_count = 0;
	avformat_close_input(format);
}

static void report(const char *name, int threads, int shown)
{
	const double n = shown ? shown : 1;
	xsdk_log_write("  %d references of %.1f MB, %d at most in use, and %d of %.1f MB to show; waited: %.2f ms for one, FFmpeg's threads %.2f to begin,"
		" %.2f for records", queue.slots, queue.gpu.frame_bytes / 1048576.0, queue.most_used[0], queue.most_used[1], queue.shown.bytes / 1048576.0, queue.slot_ms / n, queue.begin_ms / n, queue.chunk_ms / n);
	xsdk_log_write("  chunks used of units, transforms, cells, intra: %d of %d, %d of %d, %d of %d, %d of %d; %s, %d threads",
		queue.pools[0].chunks - queue.pools[0].least_free, queue.pools[0].chunks, queue.pools[1].chunks - queue.pools[1].least_free, queue.pools[1].chunks,
		queue.pools[2].chunks - queue.pools[2].least_free, queue.pools[2].chunks, queue.pools[3].chunks - queue.pools[3].least_free, queue.pools[3].chunks, name, threads);
	xsdk_log_write("  memory: lists of %u and %u KB, grown %d times; records of units, transforms, intra %u, %u, %u KB of %u, %u, %u",
		(unsigned)(queue.works[0].memory_dwords >> 8), (unsigned)(queue.works[1].memory_dwords >> 8), queue.works[0].grown + queue.works[1].grown,
		(unsigned)(queue.pools[0].taken >> 10), (unsigned)(queue.pools[1].taken >> 10), (unsigned)(queue.pools[3].taken >> 10),
		(unsigned)(queue.pools[0].bytes >> 10), (unsigned)(queue.pools[1].bytes >> 10), (unsigned)(queue.pools[3].bytes >> 10));
}

bool play(const char *path, int limit, int threads, bool verify, char *text, int text_bytes)
{
	const AVCodec *const decoder = avcodec_find_decoder(AV_CODEC_ID_HEVC);
	const char *const name = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
	const AVCodecParameters *p = NULL;
	AVFormatContext *format = NULL;
	AVCodecContext *c = NULL, *own = NULL;
	Result parsed = { 0 }, alone = { 0 }, r = { 0 };
	double parse_ms = 0, own_ms = 0, ms = 0;
	int refused = 0, errors = 0;
	bool opened = load(path, limit, &format, &p);
	if (opened && !verify) {
		opened = open_queue(threads) && (c = context_for(p, threads));
		if (opened) {
			queue.parse_alone = true;
			hevc_queue_attach(&queue, c);
			opened = avcodec_open2(c, decoder, NULL) >= 0;
		}
		if (opened)
			parse_ms = decode(c, NULL, 0, packet_count, true, true, &parsed);
		report(name, threads, parsed.shown);
		avcodec_free_context(&c);
		close_queue();
		if (parse_only) {
			snprintf(text, text_bytes, "%.60s, %d threads, the bitstream alone: %.2f ms a picture", name, threads, parse_ms / (parsed.shown ? parsed.shown : 1));
			unload(&format);
			return opened && parsed.shown;
		}
		if (opened && (c = context_for(p, threads)) && avcodec_open2(c, decoder, NULL) >= 0)
			own_ms = decode(c, NULL, 0, packet_count < 120 ? packet_count : 120, false, true, &alone);
		avcodec_free_context(&c);
	}
	if (opened && (opened = open_queue(threads))) {
		opened = (c = context_for(p, threads));
		if (opened) {
			hevc_queue_attach(&queue, c);
			opened = avcodec_open2(c, decoder, NULL) >= 0 && (!verify || ((own = context_for(p, 1)) && avcodec_open2(own, decoder, NULL) >= 0));
		}
		if (opened)
			ms = decode(c, own, 0, packet_count, true, true, &r);
		refused = hevc_queue_refused(&queue);
		errors = queue.errors;
		if (!refused)
			report(name, threads, r.shown);
		avcodec_free_context(&c);
		avcodec_free_context(&own);
		const double n = r.shown ? r.shown : 1;
		if (!verify)
			xsdk_log_write("| %s | %d threads | %.1f pictures a second, %.2f ms each | the bitstream alone %.2f ms | lists %.2f (most %.2f), commands %.2f, the GPU %.2f"
				" (most %.2f), the queue's thread idle %.2f ms | FFmpeg's own decoding %.2f ms |", name, threads, n * 1000 / ms, ms / n,
				parse_ms / (parsed.shown ? parsed.shown : 1), queue.list_ms / n, queue.most_list_ms, queue.send_ms / n, queue.gpu_ms / n, queue.most_gpu_ms,
				queue.wait_ms / n, own_ms / (alone.shown ? alone.shown : 1));
		close_queue();
	}
	snprintf(text, text_bytes, "%.60s, %d threads%s: %d frames of %d, %d wrong, %d failed, %d errors, refused %d", name, threads,
		verify ? ", against FFmpeg" : " at once", r.shown, verify ? r.own : parsed.shown, r.wrong, r.failed, errors, refused);
	const int expected = verify ? r.own : parsed.shown;
	const bool good = expect_refusal ? opened && refused && !r.wrong : opened && !refused && r.shown && r.shown == expected && !r.wrong && !r.failed && !errors;
	unload(&format);
	return good;
}

static void damage(unsigned seed)
{
	for (int i = 1; i < packet_count; i++)
		if ((seed = seed * 1103515245 + 12345) >> 16 & 1 && av_packet_make_writable(packets[i]) >= 0)
			for (int k = 0; k < 3 && packets[i]->size > 40; k++) {
				seed = seed * 1103515245 + 12345;
				packets[i]->data[20 + (seed >> 8) % (packets[i]->size - 20)] ^= 1 << (seed & 7);
			}
}

bool abuse(const char *path, int limit, int threads, char *text, int text_bytes)
{
	const AVCodec *const decoder = avcodec_find_decoder(AV_CODEC_ID_HEVC);
	const AVCodecParameters *p = NULL;
	AVFormatContext *format = NULL;
	AVCodecContext *c = NULL, *own = NULL;
	Result sought = { 0 }, damaged = { 0 };
	const int before = closed_count;
	int substitutes = 0, refused = 0, left = 0;
	bool opened = load(path, limit, &format, &p) && open_queue(threads) && (c = context_for(p, threads)) && (own = context_for(p, 1));
	if (opened) {
		hevc_queue_attach(&queue, c);
		opened = avcodec_open2(c, decoder, NULL) >= 0 && avcodec_open2(own, decoder, NULL) >= 0;
	}
	// Back to the start, a key frame, with pictures on their way and frames held.
	for (int i = 0; opened && i < 6; i++) {
		(void)decode(c, own, 0, 3 + 5 * i < packet_count ? 3 + 5 * i : packet_count, true, false, &sought);
		avcodec_flush_buffers(c);
		avcodec_flush_buffers(own);
	}
	if (opened)
		(void)decode(c, own, 0, packet_count, true, true, &sought);
	avcodec_free_context(&own);
	for (int i = 0; opened && i < 4; i++) {
		damage(i * 77 + 1);
		avcodec_flush_buffers(c);
		(void)decode(c, NULL, 0, packet_count, true, true, &damaged);
	}
	substitutes = queue.substitutes;
	refused = hevc_queue_refused(&queue);
	// And an end in the middle, frames held longer than the queue.
	if (opened) {
		avcodec_flush_buffers(c);
		(void)decode(c, NULL, 0, packet_count / 2, true, false, &damaged);
	}
	avcodec_free_context(&c);
	close_queue();
	left = held_last - held_first;
	const bool early = left && closed_count != before;
	let_go(0);
	const bool once = closed_count == before + 1;
	snprintf(text, text_bytes, "%.60s, %d threads: %d frames over seeks, %d wrong, %d failed; damaged: %d frames, %d failed, %d substitutes, refused %d; %d held past the end%s",
		strrchr(path, '/') ? strrchr(path, '/') + 1 : path, threads, sought.shown, sought.wrong, sought.failed, damaged.shown, damaged.failed, substitutes, refused, left,
		early ? ", closed early" : once ? "" : ", never closed");
	unload(&format);
	return opened && sought.shown && !sought.wrong && !sought.failed && !early && once;
}

#ifdef PLAY_MAIN
// play <play|parse|verify|refuse|abuse> <pictures> <threads> <clip>; HOLD: frames held at once, FRAMES: the most the queue may have, PAUSE: seconds before the tenth
int main(int count, char **args)
{
	static char text[400];
	if (count != 5)
		return 2;
	av_log_set_level(AV_LOG_FATAL);
	const int limit = atoi(args[2]), threads = atoi(args[3]);
	if (getenv("HOLD"))
		play_hold = atoi(getenv("HOLD"));
	parse_only = args[1][1] == 'a';
	expect_refusal = args[1][0] == 'r';
	if (getenv("PAUSE"))
		play_pause = atoi(getenv("PAUSE"));
	if (getenv("FRAMES"))
		play_frames = atoi(getenv("FRAMES"));
	const bool good = args[1][0] == 'a' ? abuse(args[4], limit, threads, text, sizeof(text)) : play(args[4], limit, threads, args[1][0] != 'p', text, sizeof(text));
	xsdk_log_write("%s: %s; %d faults", good && !pc_gpu.faults ? "PASS" : "FAIL", text, pc_gpu.faults);
	return !good || pc_gpu.faults;
}
#endif
