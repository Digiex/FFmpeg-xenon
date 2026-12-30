// H.264 decoded by both processors at once: FFmpeg's frame threads parse pictures into records, a thread of the queue's
// makes the lists and hands them to the GPU in decoding order, and the frames FFmpeg gives back have their samples in memory both
// processors see, once h264_queue_wait has returned.
//
//   H264Queue q;
//   h264_queue_open(&q, macroblocks across, down, &options);
//   h264_queue_attach(&q, context);              // before avcodec_open2(), with thread_count set
//   ... avcodec_receive_frame(context, frame); h264_queue_wait(&q, frame); use it; av_frame_unref(frame); ...
//   avcodec_free_context(&context); h264_queue_close(&q);   // with no frame left
#ifndef H264_QUEUE_H
#define H264_QUEUE_H
#include <pthread.h>

#include "libavcodec/avcodec.h"
#include "libavcodec/h264_recorder.h"
#include "h264_gpu.h"

enum { H264_QUEUE_PICTURES = 16, H264_QUEUE_WORKS = 2 };

typedef struct {
	int pictures;         // whose records there is memory for, 2 to H264_QUEUE_PICTURES; more than the decoder has threads
	int hardware_thread;  // the queue's thread's, or -1
	// Held while the GPU's commands are written, for a program that draws from another thread. May be NULL.
	void (*lock)(void *opaque);
	void (*unlock)(void *opaque);
	void *opaque;
} H264QueueOptions;

typedef struct H264Queue H264Queue;

typedef struct {
	H264Queue *queue;
	int number, error;
	bool used, done;
} H264Surface;

typedef struct {
	H264Records records;
	int surface, error;
	bool ended, sent;
	uint32_t fence;
} H264Job;

struct H264Queue {
	H264Gpu gpu;
	H264QueueOptions options;
	H264Recorder recorder;
	H264Job jobs[H264_QUEUE_PICTURES];
	H264Work works[H264_QUEUE_WORKS];
	H264Surface surfaces[JX_PICTURES];
	// In decoding order: pictures begun, handed to the GPU, and finished. Picture n has job n % pictures and work n % 2.
	unsigned begun, sent, finished;
	bool stopping, running;
	int errors, surfaces_used;
	pthread_t thread;
	pthread_mutex_t mutex;
	pthread_cond_t changed;
	// Sums over the finished pictures.
	double list_ms, send_ms, gpu_ms, wait_ms;  // wait: the thread had nothing to do
};

bool h264_queue_open(H264Queue *q, int width, int height, const H264QueueOptions *options);
void h264_queue_attach(H264Queue *q, AVCodecContext *context);
// Until the frame is whole: 0, or an AVERROR if it has not been made.
int h264_queue_wait(H264Queue *q, const AVFrame *frame);
void h264_queue_close(H264Queue *q);
#endif
