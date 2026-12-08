// HEVC on the console: a profile window, then timed decodes in the player's and other thread layouts.
//
// 1. "profile": decodes samples/hevc_720.mkv on one thread, named "hevc", placed on hardware thread 3 (where the
//    ADK player's video thread runs), over and over for PROFILE_SECONDS, for xbdm_profile.py to sample.
// 2. "bench": each clip of samples/list.txt whose name starts with "hevc", in each configuration below, from a
//    thread on hardware thread 3; frames a second of decoding alone (packets demuxed into memory first).
#define _GNU_SOURCE
#include <libavcodec/avcodec.h>
#include <libavutil/cpu.h>
#include <libavutil/xsdk.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <xsdk/log.h>
#include <xsdk/thread.h>

#include "check.h"

enum { PROFILE_SECONDS = 45, DECODE_HARDWARE_THREAD = 3 };

typedef struct {
	const char *label;
	int threads;
	unsigned mask;  // av_xsdk_set_hardware_threads
	int thread_type;
	enum AVDiscard skip_loop_filter;
	enum AVDiscard skip_frame;
	int flags2;
} Config;

static const Config configs[] = {
	{ "1t", 1, 0x08, FF_THREAD_FRAME | FF_THREAD_SLICE, AVDISCARD_DEFAULT, AVDISCARD_DEFAULT, 0 },
	{ "1t nolf", 1, 0x08, FF_THREAD_FRAME | FF_THREAD_SLICE, AVDISCARD_ALL, AVDISCARD_DEFAULT, 0 },
	{ "player 3t@345", 3, 0x38, FF_THREAD_FRAME | FF_THREAD_SLICE, AVDISCARD_DEFAULT, AVDISCARD_DEFAULT, 0 },
	{ "player 3t@345 nolf", 3, 0x38, FF_THREAD_FRAME | FF_THREAD_SLICE, AVDISCARD_ALL, AVDISCARD_DEFAULT, 0 },
	{ "player 3t@345 nonref", 3, 0x38, FF_THREAD_FRAME | FF_THREAD_SLICE, AVDISCARD_ALL, AVDISCARD_NONREF, 0 },
	{ "4t@2345", 4, 0x3C, FF_THREAD_FRAME | FF_THREAD_SLICE, AVDISCARD_DEFAULT, AVDISCARD_DEFAULT, 0 },
	{ "5t@12345", 5, 0x3E, FF_THREAD_FRAME | FF_THREAD_SLICE, AVDISCARD_DEFAULT, AVDISCARD_DEFAULT, 0 },
	{ "6t@all", 6, 0x3F, FF_THREAD_FRAME | FF_THREAD_SLICE, AVDISCARD_DEFAULT, AVDISCARD_DEFAULT, 0 },
	{ "6t@all nolf", 6, 0x3F, FF_THREAD_FRAME | FF_THREAD_SLICE, AVDISCARD_ALL, AVDISCARD_DEFAULT, 0 },
	{ "6t@all slice only", 6, 0x3F, FF_THREAD_SLICE, AVDISCARD_DEFAULT, AVDISCARD_DEFAULT, 0 },
	{ "1t fast", 1, 0x08, FF_THREAD_FRAME | FF_THREAD_SLICE, AVDISCARD_DEFAULT, AVDISCARD_DEFAULT, AV_CODEC_FLAG2_FAST },
};
enum { CONFIGS = sizeof(configs) / sizeof(configs[0]) };

// Decodes the clip's video stream once; returns frames out and the seconds spent decoding, and the packets fed.
static int decode(const CheckClip *clip, const Config *config, double *seconds, int *packets_fed, int *active)
{
	const CheckStream *stream = &clip->streams[0];
	const AVCodec *codec = avcodec_find_decoder(stream->parameters->codec_id);
	AVCodecContext *c = avcodec_alloc_context3(codec);
	avcodec_parameters_to_context(c, stream->parameters);
	c->pkt_timebase = stream->time_base;
	c->thread_count = config->threads;
	c->thread_type = config->thread_type;
	c->skip_loop_filter = config->skip_loop_filter;
	c->skip_frame = config->skip_frame;
	c->flags2 |= config->flags2;
	av_xsdk_set_hardware_threads(config->mask);
	if (avcodec_open2(c, codec, NULL) < 0) {
		avcodec_free_context(&c);
		return -1;
	}
	*active = c->active_thread_type;
	AVFrame *frame = av_frame_alloc();
	int frames = 0;
	const double start = check_now();
	for (int i = 0; i <= stream->packet_count; i++) {
		int r = avcodec_send_packet(c, i < stream->packet_count ? stream->packets[i] : NULL);
		while (avcodec_receive_frame(c, frame) >= 0)
			frames++;
		if (r == AVERROR(EAGAIN))
			i--;
	}
	*seconds = check_now() - start;
	*packets_fed = stream->packet_count;
	av_frame_free(&frame);
	avcodec_free_context(&c);
	return frames;
}

static int video_slot(CheckClip *clip)
{
	for (int s = 0; s < clip->stream_count; s++)
		if (clip->streams[s].type == AVMEDIA_TYPE_VIDEO)
			return s;
	return -1;
}

static void *work(void *unused)
{
	(void)unused;
	CheckClip clip;
	if (check_load("samples/hevc_720.mkv", &clip) < 0) {
		xsdk_log_write("hevc_720.mkv doesn't load");
		return NULL;
	}
	int slot = video_slot(&clip);
	if (slot > 0)
		clip.streams[0] = clip.streams[slot];
	xsdk_log_write("profile: start (decoding hevc_720.mkv on one thread for %d s)", PROFILE_SECONDS);
	const double start = check_now();
	int frames = 0, runs = 0;
	double seconds = 0;
	while (check_now() - start < PROFILE_SECONDS) {
		double s;
		int fed, active;
		frames += decode(&clip, &configs[0], &s, &fed, &active);
		seconds += s;
		runs++;
	}
	xsdk_log_write("profile: end, %d runs, %.1f fps", runs, frames / seconds);
	check_free(&clip);

	xsdk_log_write("| clip | config | threads | frames | packets | fps (frames out) | packets/s |");
	FILE *list = fopen("samples/list.txt", "r");
	char line[128];
	while (list && fgets(line, sizeof(line), list)) {
		char name[96];
		if (sscanf(line, "%95s", name) != 1 || strncmp(name, "hevc", 4))
			continue;
		char path[160];
		snprintf(path, sizeof(path), "samples/%s", name);
		if (check_load(path, &clip) < 0)
			continue;
		slot = video_slot(&clip);
		if (slot > 0)
			clip.streams[0] = clip.streams[slot];
		for (int c = 0; c < CONFIGS; c++) {
			double s;
			int fed, active;
			const int out = decode(&clip, &configs[c], &s, &fed, &active);
			xsdk_log_write("| %s | %s | %s | %d | %d | %.1f | %.1f |", name, configs[c].label,
				active == FF_THREAD_FRAME ? "frame" : active == FF_THREAD_SLICE ? "slice" : "none", out, fed,
				out / s, fed / s);
		}
		check_free(&clip);
	}
	if (list)
		fclose(list);
	return NULL;
}

int main(void)
{
	xsdk_log_write("hevcbench: FFmpeg %s, CPU flags 0x%x", av_version_info(), (unsigned)av_get_cpu_flags());
	pthread_t thread;
	pthread_create(&thread, NULL, work, NULL);
	xsdk_thread_place(xsdk_pthread_handle(thread), DECODE_HARDWARE_THREAD);
	pthread_join(thread, NULL);
	xsdk_log_write("hevcbench: done");
	return 0;
}
