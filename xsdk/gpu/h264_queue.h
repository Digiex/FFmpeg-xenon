// H.264 decoded by both processors at once: FFmpeg's frame threads parse pictures into records, a thread of the queue's
// makes the lists and hands them to the GPU in decoding order, and the frames FFmpeg gives back have their samples in memory both
// processors see, once h264_queue_wait has returned.
//
//   H264Queue q;
//   h264_queue_open(&q, macroblocks across, down, &options);
//   h264_queue_attach(&q, context);              // before avcodec_open2(), with thread_count set
//   ... avcodec_receive_frame(context, frame); h264_queue_wait(&q, frame); use it; av_frame_unref(frame); ...
//   avcodec_free_context(&context); h264_queue_close(&q);   // frames may be left: options.closed
#ifndef H264_QUEUE_H
#define H264_QUEUE_H
#include <pthread.h>

#include "libavcodec/avcodec.h"
#include "libavcodec/h264_recorder.h"
#include "h264_gpu.h"

enum { H264_QUEUE_PICTURES = 16, H264_QUEUE_WORKS = 2, H264_QUEUE_CHUNK = 2048, H264_QUEUE_CHUNKS = 512 };

typedef struct {
	int pictures;         // whose records there is memory for, 2 to H264_QUEUE_PICTURES; more than the decoder has threads
	int hardware_thread;  // the queue's thread's, or -1
	// Held while the GPU's commands are written, for a program that draws from another thread. May be NULL.
	void (*lock)(void *opaque);
	void (*unlock)(void *opaque);
	void *opaque;
	// After h264_queue_close, once the last frame has gone too, on whatever thread let it go: the queue's memory is the
	// caller's again. May be NULL.
	void (*closed)(void *opaque);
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
	int chunk, chunks;    // the last it has of the cells, -1 for none, and how many
	uint32_t fence;
} H264Job;

struct H264Queue {
	H264Gpu gpu;
	H264QueueOptions options;
	H264Recorder recorder;
	H264Job jobs[H264_QUEUE_PICTURES];
	H264Work works[H264_QUEUE_WORKS];
	// The pictures' coefficients share memory, handed out H264_QUEUE_CHUNK cells at a time: next_chunk links a picture's, and
	// those free. What a whole picture can need, worst_chunks, is there for the oldest that isn't parsed.
	H264Cell *cells;
	int16_t next_chunk[H264_QUEUE_CHUNKS];
	int free_chunk, free_chunks, worst_chunks, least_free_chunks;
	bool skip_filter;     // h264_queue_skip_filter's
	H264Surface surfaces[JX_PICTURES];
	// In decoding order: pictures begun, handed to the GPU, and finished. Picture n has job n % pictures and work n % 2.
	unsigned begun, sent, finished;
	bool stopping, running;
	bool orphaned;        // closed, with frames left
	int refused;          // h264_queue_refused's
	int errors, surfaces_used;
	pthread_t thread;
	pthread_mutex_t mutex;
	pthread_cond_t changed;
	// Sums over the finished pictures.
	double list_ms, send_ms, gpu_ms, wait_ms;  // wait: the thread had nothing to do
	// What FFmpeg's threads waited, all together, to begin a picture and for memory for coefficients; the chunks taken.
	double begin_ms, chunk_ms;
	unsigned all_chunks;
};

bool h264_queue_open(H264Queue *q, int width, int height, const H264QueueOptions *options);
void h264_queue_attach(H264Queue *q, AVCodecContext *context);
// Until the frame is whole: 0, or an AVERROR if it has not been made.
int h264_queue_wait(H264Queue *q, const AVFrame *frame);
// The pictures handed to the GPU from now on go without the loop filter, or with it again. They aren't the standard's then.
void h264_queue_skip_filter(H264Queue *q, bool skip);
// Why the stream can't be decoded this way, an AVERROR, or 0: its pictures are of a kind the records don't take, or there
// isn't the memory. Damaged pictures aren't a reason; h264_queue_wait says so of each.
int h264_queue_refused(H264Queue *q);
// Whether the frame's samples are the queue's, and the start of its memory then: Y, Cb and Cr with their borders, each a
// linear texture (H264_GPU_ROW, H264_GPU_PLANE).
bool h264_queue_owns(const H264Queue *q, const AVFrame *frame, volatile uint32_t **memory);
// Frees what decoding took, and the frames once none is left. What drew one has to be in the GPU's commands before the
// frame goes.
void h264_queue_close(H264Queue *q);
#endif
