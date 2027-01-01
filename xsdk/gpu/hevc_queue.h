// HEVC decoded by both processors at once, as h264_queue.h does H.264: FFmpeg's frame threads parse pictures into records, a
// thread of the queue's makes the lists and hands them to the GPU in decoding order. 4:2:0 of 8 to 12 bits.
//
//   HevcQueue q;
//   hevc_queue_open(&q, &options);
//   hevc_queue_attach(&q, context);              // before avcodec_open2(), with thread_count set
//   ... avcodec_receive_frame(context, frame); hevc_queue_wait(&q, frame); use it; av_frame_unref(frame); ...
//   avcodec_free_context(&context); hevc_queue_close(&q);   // frames may be left: options.closed
//
// A picture is made twice: as others are predicted from it, in samples of 16 bits, and with 8 bits for the screen. It has the
// memory from when it is drawn, so those still being parsed have none. The first kind lie in one piece no longer than a stream
// reaches, as many as the stream says a decoder has to keep; FFmpeg and the pictures made from them hold those, and
// hevc_queue_wait takes the caller's hold of one away. The second are the caller's to hold, up to options.frames. A caller that
// holds them all and waits for another gets AVERROR(ENOMEM) after a while, and the stream is refused.
#ifndef HEVC_QUEUE_H
#define HEVC_QUEUE_H
#include <pthread.h>

#include "libavcodec/avcodec.h"
#include "libavcodec/hevc_recorder.h"
#include "hevc_gpu.h"

enum { HEVC_QUEUE_PICTURES = 16, HEVC_QUEUE_WORKS = 2, HEVC_QUEUE_SURFACES = 64, HEVC_QUEUE_SLOTS = 17, HEVC_QUEUE_FRAMES = 32 };

typedef struct {
	int pictures;         // whose records there is memory for, 2 to HEVC_QUEUE_PICTURES; more than the decoder has threads
	int hardware_thread;  // the queue's thread's, or -1
	int frames;           // the most of 8 bits, taken as they are needed: the caller's and what the stream shows later. Up to HEVC_QUEUE_FRAMES
	// Held while the GPU's commands are written, for a program that draws from another thread. May be NULL.
	void (*lock)(void *opaque);
	void (*unlock)(void *opaque);
	void *opaque;
	// After hevc_queue_close, once the last frame has gone too, on whatever thread let it go: the queue's memory is the
	// caller's again. May be NULL.
	void (*closed)(void *opaque);
} HevcQueueOptions;

typedef struct HevcQueue HevcQueue;

enum { HEVC_REFERENCE, HEVC_SHOWN };

// A picture's number in the records.
typedef struct {
	HevcQueue *queue;
	int number, error;
	int holds[2];         // of the reference, of the shown: FFmpeg's or the caller's, and pictures' not yet drawn
	int memory[2];        // which slot and which frame it has, or -1
	bool done;
} HevcSurface;

// Records of a kind, handed out a chunk at a time. What a whole picture can need, worst, is there for the oldest picture that
// isn't parsed.
typedef struct {
	void *data;
	uint16_t *free;       // the chunks that are, free_count of them
	int chunks, worst, free_count, least_free;
	uint32_t bytes, taken;  // reserved, and with memory behind them so far; all of the cells', which the GPU reads
} HevcQueuePool;

typedef struct {
	HevcGpuRecords records;
	HevcSlice *slices;
	HevcSao (*saos)[3];
	HxSpan *spans[HEVC_POOLS];
	int span_counts[HEVC_POOLS];
	uint64_t references;  // the surfaces it is made from
	int surface, error;
	bool ended, sent;
	uint32_t fence;
} HevcJob;

struct HevcQueue {
	HevcGpu gpu;
	HevcQueueOptions options;
	HEVCRecorder recorder;
	HevcJob jobs[HEVC_QUEUE_PICTURES];
	HevcGpuWork works[HEVC_QUEUE_WORKS];
	HevcQueuePool pools[HEVC_POOLS];
	HevcSurface surfaces[HEVC_QUEUE_SURFACES];
	volatile uint32_t *references;        // slots * gpu.frame_bytes
	volatile uint32_t *frames[HEVC_QUEUE_FRAMES];
	HevcGpuShown shown;
	int bits, buffering;                  // of the stream, once open: how many pictures it has a decoder keep
	int slots, frame_limit;
	bool used[2][HEVC_QUEUE_FRAMES];      // slots and frames
	bool skip_filter, opened;     // opened: the first picture has said how large it all is
	bool parse_alone;             // to measure that: pictures are parsed and not made
	// In decoding order: pictures begun, handed to the GPU, and finished. Picture n has job n % pictures and work n % 2.
	unsigned begun, sent, finished;
	bool stopping, running;
	bool orphaned;                // closed, with frames left
	int refused;                  // hevc_queue_refused's
	int errors, surfaces_used, waiting;
	pthread_t thread;
	pthread_mutex_t mutex;
	pthread_cond_t changed;
	// Sums over the finished pictures; most of a picture's.
	double list_ms, send_ms, gpu_ms, wait_ms, slot_ms;  // wait: the thread had nothing to do; slot: all memory was held
	double most_list_ms, most_gpu_ms;
	// What FFmpeg's threads waited, all together, to begin a picture and for memory for records.
	double begin_ms, chunk_ms;
	int most_used[2], substitutes;  // substitutes: references never made, for which another picture stood in
};

typedef struct {
	volatile uint32_t *memory;    // the start of a plane with its borders, a byte a sample, a linear texture (HEVC_GPU_ROW, HEVC_GPU_PLANE)
	uint32_t pitch;               // bytes
	int rows, left, above;        // rows: with the borders; samples and rows to the first of the picture as FFmpeg crops it
} HevcQueuePlane;

bool hevc_queue_open(HevcQueue *q, const HevcQueueOptions *options);
void hevc_queue_attach(HevcQueue *q, AVCodecContext *context);
// Until the frame is whole: 0, or an AVERROR if it has not been made. Before that a frame's data point nowhere; after 0 they are the
// picture of 8 bits, and so is its format.
int hevc_queue_wait(HevcQueue *q, AVFrame *frame);
// How many frames of 8 bits the caller can hold, one it waits for among them, without stopping the decoder. Less once the stream is known
// and when memory runs out: to be asked again with every frame.
int hevc_queue_ahead(HevcQueue *q);
// Whether the frame is the queue's and has been waited for; its planes then, for as long as the caller holds it. Also after
// hevc_queue_close.
bool hevc_queue_owns(HevcQueue *q, const AVFrame *frame, HevcQueuePlane planes[3]);
// The pictures handed to the GPU from now on go without the loop filter, or with it again. They aren't the standard's then.
void hevc_queue_skip_filter(HevcQueue *q, bool skip);
// Why the stream can't be decoded this way, an AVERROR, or 0: its pictures are of a kind the records or the lists don't take,
// or there isn't the memory. Damaged pictures aren't a reason; hevc_queue_wait says so of each.
int hevc_queue_refused(HevcQueue *q);
// Frees what decoding took, and the frames once none is left. What drew one has to be in the GPU's commands before the
// frame goes.
void hevc_queue_close(HevcQueue *q);
#endif
