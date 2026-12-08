// The decoding both halves of the check share: the PC's reference writer (host.c) and the console's title (title.c)
// decode a clip with this code, so their checksums are comparable byte for byte.
#ifndef FFCHECK_CHECK_H
#define FFCHECK_CHECK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>

enum {
	CHECK_MAX_STREAMS = 2,
	CHECK_MAX_FRAMES = 1024,
};

// One stream of a clip, its packets demuxed into memory, so that decoding is timed alone.
typedef struct {
	int index;
	enum AVMediaType type;
	AVCodecParameters *parameters;
	AVRational time_base;
	AVPacket **packets;
	int packet_count;
	int packet_capacity;
} CheckStream;

typedef struct {
	char name[64];
	CheckStream streams[CHECK_MAX_STREAMS];
	int stream_count;
} CheckClip;

typedef struct {
	int threads;     // the decoder's thread_count: 1, or Xenon's 6 hardware threads
	bool altivec;    // false forces FFmpeg's C code (av_force_cpu_flags(0)) while the decoder opens
	bool bitexact;   // AV_CODEC_FLAG_BITEXACT and the simple IDCT, for the checksums
	bool hash;       // MD5 of every frame; off for the timed runs
	// Audio comes out as interleaved s16 (libswresample); with this set, every sample goes here too.
	void (*on_pcm)(void *context, const int16_t *samples, int count);
	void *pcm_context;
	bool keep_first;  // video: keep the first frame (CheckResult.first) for check_sws
} CheckOptions;

typedef struct {
	char codec[32];
	int width, height;      // video
	char pixel_format[24];  // video
	int sample_rate, channels;  // audio
	int frames;
	int64_t samples;  // audio: per channel
	uint8_t md5[16];  // over every frame's bytes in order: video planes packed, audio s16 little-endian
	uint8_t frame_md5[CHECK_MAX_FRAMES][16];  // video, frame by frame
	double seconds;   // time spent in avcodec_send_packet and avcodec_receive_frame
	int active_thread_type;  // what the decoder turned on: FF_THREAD_FRAME, FF_THREAD_SLICE or 0
	int thread_count;        // the threads it ended up with
	AVFrame *first;   // with keep_first; the caller frees it (av_frame_free)
	char error[128];
} CheckResult;

// Demuxes the first video and the first audio stream of the file into memory.
int check_load(const char *path, CheckClip *clip);
void check_free(CheckClip *clip);
int check_decode(const CheckClip *clip, int slot, const CheckOptions *options, CheckResult *result);
// Converts a frame to another pixel format, the same size, iterations times, with libswscale's bilinear scaler and
// its bit-exact flags; the MD5 is of the last result's packed bytes.
int check_sws(const AVFrame *source, enum AVPixelFormat format, bool altivec, int iterations, uint8_t md5[16],
	double *seconds);
void check_hex(const uint8_t md5[16], char text[33]);
double check_now(void);

#endif
