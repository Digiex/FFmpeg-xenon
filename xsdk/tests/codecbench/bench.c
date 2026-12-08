// Any clip on the console: an optional profile window, then timed decodes of each clip's video in the ADK player's
// thread layout and others, and of its sound.
//
// 1. "profile" (samples/profile.txt, "<clip> <seconds>"): decodes that clip's video on one thread, placed on hardware
//    thread 3, over and over for that long, for xbdm_profile.py to sample.
// 2. "bench": each clip of samples/list.txt, its video in each configuration below and its sound on one thread, from a
//    thread on hardware thread 3; frames a second of decoding alone (packets demuxed into memory first), and how many
//    times faster than real time.
#define _GNU_SOURCE
#include <libavcodec/avcodec.h>
#include <libavutil/cpu.h>
#include <libavutil/pixdesc.h>
#include <libavutil/xsdk.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <xsdk/log.h>
#include <xsdk/thread.h>

#include "check.h"

enum { DECODE_HARDWARE_THREAD = 3 };

typedef struct {
	const char *label;
	int threads;
	unsigned mask;  // av_xsdk_set_hardware_threads
	int thread_type;
	enum AVDiscard skip_loop_filter;
} Config;

static const Config configs[] = {
	{ "1t", 1, 0x08, FF_THREAD_FRAME | FF_THREAD_SLICE, AVDISCARD_DEFAULT },
	{ "player 5t@12345", 5, 0x3E, FF_THREAD_FRAME | FF_THREAD_SLICE, AVDISCARD_DEFAULT },
	{ "player 5t@12345 nolf", 5, 0x3E, FF_THREAD_FRAME | FF_THREAD_SLICE, AVDISCARD_ALL },
	{ "6t@all", 6, 0x3F, FF_THREAD_FRAME | FF_THREAD_SLICE, AVDISCARD_DEFAULT },
};
enum { CONFIGS = sizeof(configs) / sizeof(configs[0]) };

static int slot_of(const CheckClip *clip, enum AVMediaType type)
{
	for (int s = 0; s < clip->stream_count; s++)
		if (clip->streams[s].type == type)
			return s;
	return -1;
}

// Decodes a stream once; returns the frames out (audio: the samples per channel in *samples) and the seconds spent.
static int decode(const CheckStream *stream, const Config *config, double *seconds, int64_t *samples, int *active)
{
	const AVCodec *codec = avcodec_find_decoder(stream->parameters->codec_id);
	if (!codec)
		return -1;
	AVCodecContext *c = avcodec_alloc_context3(codec);
	avcodec_parameters_to_context(c, stream->parameters);
	c->pkt_timebase = stream->time_base;
	c->thread_count = config->threads;
	c->thread_type = config->thread_type;
	c->skip_loop_filter = config->skip_loop_filter;
	av_xsdk_set_hardware_threads(config->mask);
	if (avcodec_open2(c, codec, NULL) < 0) {
		avcodec_free_context(&c);
		return -1;
	}
	*active = c->active_thread_type;
	AVFrame *frame = av_frame_alloc();
	int frames = 0;
	*samples = 0;
	const double start = check_now();
	for (int i = 0; i <= stream->packet_count; i++) {
		int r = avcodec_send_packet(c, i < stream->packet_count ? stream->packets[i] : NULL);
		while (avcodec_receive_frame(c, frame) >= 0) {
			frames++;
			*samples += frame->nb_samples;
		}
		if (r == AVERROR(EAGAIN))
			i--;
	}
	*seconds = check_now() - start;
	av_frame_free(&frame);
	avcodec_free_context(&c);
	return frames;
}

// The stream's length, from its packets' times.
static double stream_seconds(const CheckStream *stream)
{
	int64_t lo = AV_NOPTS_VALUE, hi = AV_NOPTS_VALUE;
	for (int i = 0; i < stream->packet_count; i++) {
		const AVPacket *p = stream->packets[i];
		if (p->pts == AV_NOPTS_VALUE)
			continue;
		if (lo == AV_NOPTS_VALUE || p->pts < lo)
			lo = p->pts;
		if (hi == AV_NOPTS_VALUE || p->pts + p->duration > hi)
			hi = p->pts + p->duration;
	}
	return lo == AV_NOPTS_VALUE ? 0 : (hi - lo) * av_q2d(stream->time_base);
}

static void profile(void)
{
	FILE *file = fopen("samples/profile.txt", "r");
	char name[96];
	int seconds = 0;
	if (!file)
		return;
	const int n = fscanf(file, "%95s %d", name, &seconds);
	fclose(file);
	if (n != 2)
		return;
	char path[160];
	snprintf(path, sizeof(path), "samples/%s", name);
	CheckClip clip;
	if (check_load(path, &clip) < 0) {
		xsdk_log_write("profile: %s doesn't load", name);
		return;
	}
	const int v = slot_of(&clip, AVMEDIA_TYPE_VIDEO);
	xsdk_log_write("profile: start (decoding %s on one thread for %d s)", name, seconds);
	const double start = check_now();
	int frames = 0, runs = 0;
	double spent = 0;
	while (v >= 0 && check_now() - start < seconds) {
		double s;
		int64_t samples;
		int active;
		frames += decode(&clip.streams[v], &configs[0], &s, &samples, &active);
		spent += s;
		runs++;
	}
	xsdk_log_write("profile: end, %d runs, %.1f fps", runs, spent > 0 ? frames / spent : 0);
	check_free(&clip);
}

static void *work(void *unused)
{
	(void)unused;
	profile();
	xsdk_log_write("| clip | stream | config | threads | frames | seconds of media | fps | x real time |");
	FILE *list = fopen("samples/list.txt", "r");
	char line[128];
	while (list && fgets(line, sizeof(line), list)) {
		char name[96];
		if (sscanf(line, "%95s", name) != 1)
			continue;
		char path[160];
		snprintf(path, sizeof(path), "samples/%s", name);
		CheckClip clip;
		if (check_load(path, &clip) < 0) {
			xsdk_log_write("%s doesn't load", name);
			continue;
		}
		const int v = slot_of(&clip, AVMEDIA_TYPE_VIDEO), a = slot_of(&clip, AVMEDIA_TYPE_AUDIO);
		if (v >= 0) {
			const CheckStream *stream = &clip.streams[v];
			const double media = stream_seconds(stream);
			const AVCodecParameters *p = stream->parameters;
			xsdk_log_write("%s: %s %dx%d %s, %d packets, %.2f s", name, avcodec_get_name(p->codec_id), p->width,
				p->height, av_get_pix_fmt_name(p->format), stream->packet_count, media);
			for (int c = 0; c < CONFIGS; c++) {
				double s;
				int64_t samples;
				int active;
				const int out = decode(stream, &configs[c], &s, &samples, &active);
				xsdk_log_write("| %s | %s | %s | %s | %d | %.2f | %.1f | %.2f |", name, avcodec_get_name(p->codec_id),
					configs[c].label,
					active == FF_THREAD_FRAME ? "frame" : active == FF_THREAD_SLICE ? "slice" : "none", out, media,
					out / s, media / s);
			}
		}
		if (a >= 0) {
			const CheckStream *stream = &clip.streams[a];
			const Config audio = { "1t", 1, 0x02, FF_THREAD_FRAME | FF_THREAD_SLICE, AVDISCARD_DEFAULT };
			double s;
			int64_t samples;
			int active;
			const int out = decode(stream, &audio, &s, &samples, &active);
			const int rate = stream->parameters->sample_rate;
			const double media = rate > 0 ? (double)samples / rate : 0;
			xsdk_log_write("| %s | %s %dch | 1t@1 | none | %d | %.2f | %.1f | %.2f |", name,
				avcodec_get_name(stream->parameters->codec_id), stream->parameters->ch_layout.nb_channels, out, media,
				out / s, media / s);
		}
		check_free(&clip);
	}
	if (list)
		fclose(list);
	return NULL;
}

int main(void)
{
	xsdk_log_write("codecbench: FFmpeg %s, CPU flags 0x%x", av_version_info(), (unsigned)av_get_cpu_flags());
	pthread_t thread;
	pthread_create(&thread, NULL, work, NULL);
	xsdk_thread_place(xsdk_pthread_handle(thread), DECODE_HARDWARE_THREAD);
	pthread_join(thread, NULL);
	xsdk_log_write("codecbench: done");
	return 0;
}
