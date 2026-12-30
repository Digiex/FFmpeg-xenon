#include "h264_queue.h"

#include <time.h>

#include <xsdk/gpu.h>
#include <xsdk/kernel.h>
#include <xsdk/thread.h>

#include "libavutil/buffer.h"
#include "libavutil/pixdesc.h"

static double now_ms(void)
{
	struct timespec now;
	(void)clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec * 1000.0 + now.tv_nsec / 1e6;
}

static H264Surface *surface_of(const H264Queue *q, const AVFrame *frame)
{
	H264Surface *const s = frame->buf[0] ? av_buffer_get_opaque(frame->buf[0]) : NULL;
	return s >= q->surfaces && s < q->surfaces + JX_PICTURES ? s : NULL;
}

// The decoder's callbacks.

static void release(void *opaque, uint8_t *data)
{
	H264Surface *const s = opaque;
	(void)data;
	pthread_mutex_lock(&s->queue->mutex);
	// The GPU may still read or write it for earlier pictures: what takes it next comes after them in its commands.
	s->used = false;
	s->queue->surfaces_used--;
	pthread_mutex_unlock(&s->queue->mutex);
}

static int get_buffer(AVCodecContext *context, AVFrame *frame, int flags)
{
	const H264Recorder *const r = context->hwaccel_context;
	H264Queue *const q = r->opaque;
	H264Gpu *const g = &q->gpu;
	H264Surface *s = NULL;
	(void)flags;
	if ((frame->format != AV_PIX_FMT_YUV420P && frame->format != AV_PIX_FMT_YUVJ420P) || (frame->width + 15) / 16 != g->width
		|| (frame->height + 15) / 16 != g->height)
		return AVERROR(ENOSYS);
	pthread_mutex_lock(&q->mutex);
	for (int i = 0; i < JX_PICTURES && !s; i++)
		if (!q->surfaces[i].used)
			s = &q->surfaces[i];
	uint8_t *const memory = s ? (uint8_t *)h264_gpu_frame(g, s->number) : NULL;
	if (memory) {
		s->used = s->done = true;
		s->error = 0;
		q->surfaces_used++;
	}
	pthread_mutex_unlock(&q->mutex);
	if (!memory)
		return AVERROR(ENOMEM);
	frame->buf[0] = av_buffer_create(memory, g->frame_bytes, release, s, 0);
	if (!frame->buf[0]) {
		release(s, NULL);
		return AVERROR(ENOMEM);
	}
	frame->data[0] = memory + g->luma_first;
	frame->data[1] = memory + g->cb_first;
	frame->data[2] = memory + g->cr_first;
	frame->linesize[0] = g->luma_pitch;
	frame->linesize[1] = frame->linesize[2] = g->chroma_pitch;
	frame->extended_data = frame->data;
	return 0;
}

static int number(void *opaque, const AVFrame *frame)
{
	const H264Surface *const s = surface_of(opaque, frame);
	return s ? s->number : -1;
}

static int begin(void *opaque, int width, int height, H264RecorderPicture *p)
{
	H264Queue *const q = opaque;
	if (width != q->gpu.width || height != q->gpu.height)
		return AVERROR(ENOSYS);
	pthread_mutex_lock(&q->mutex);
	while (q->begun - q->finished >= (unsigned)q->options.pictures)
		pthread_cond_wait(&q->changed, &q->mutex);
	H264Job *const job = &q->jobs[q->begun++ % q->options.pictures];
	job->surface = p->number;
	job->ended = job->sent = false;
	job->error = 0;
	q->surfaces[p->number].done = false;
	pthread_mutex_unlock(&q->mutex);
	p->head = &job->records.head;
	p->slices = job->records.slices;
	p->mbs = job->records.mbs;
	p->cells = job->records.cells;
	p->fines = job->records.fines;
	p->cell_limit = q->gpu.cell_limit;
	p->user = job;
	return 0;
}

static void end(void *opaque, int number, int poc, const AVFrame *frame, const H264RecorderPicture *p)
{
	H264Queue *const q = opaque;
	H264Job *const job = p->user;
	(void)poc;
	(void)frame;
	pthread_mutex_lock(&q->mutex);
	if (job) {
		job->error = p->error;
		job->ended = true;
	} else {
		q->errors++;
		if (number >= 0 && number < JX_PICTURES)
			q->surfaces[number].error = p->error;
	}
	pthread_cond_broadcast(&q->changed);
	pthread_mutex_unlock(&q->mutex);
}

// The queue's thread.

// With the mutex held: what the GPU is done with, oldest first.
static void finish_pictures(H264Queue *q)
{
	while (q->finished != q->sent) {
		H264Job *const job = &q->jobs[q->finished % q->options.pictures];
		if (job->sent) {
			const H264Work *const w = &q->works[q->finished % H264_QUEUE_WORKS];
			if (!xsdk_gpu_fence_done(job->fence))
				return;
			q->gpu_ms += (xsdk_gpu_clock_value(w->clocks + 4 * (H264_GPU_CLOCKS - 1)) - xsdk_gpu_clock_value(w->clocks)) / 498750.0;
		}
		q->errors += job->error != 0;
		q->surfaces[job->surface].error = job->error;
		q->surfaces[job->surface].done = true;
		q->finished++;
		pthread_cond_broadcast(&q->changed);
	}
}

static void send(H264Queue *q, H264Job *job, H264Work *work)
{
	const double start = now_ms();
	if (!job->error && h264_gpu_prepare(&q->gpu, work, &job->records))
		job->error = AVERROR_INVALIDDATA;
	const double prepared = now_ms();
	q->list_ms += prepared - start;
	if (job->error)
		return;
	if (q->options.lock)
		q->options.lock(q->options.opaque);
	if (!h264_gpu_draw(&q->gpu, work, &job->records, H264_GPU_ALL))
		job->error = AVERROR_EXTERNAL;
	job->fence = xsdk_gpu_fence();
	if (q->options.unlock)
		q->options.unlock(q->options.opaque);
	job->sent = true;
	q->send_ms += now_ms() - prepared;
}

static void *run(void *opaque)
{
	H264Queue *const q = opaque;
	pthread_mutex_lock(&q->mutex);
	for (;;) {
		finish_pictures(q);
		H264Job *const job = &q->jobs[q->sent % q->options.pictures];
		const bool ready = q->sent != q->begun && job->ended;
		if (ready && q->sent - q->finished < H264_QUEUE_WORKS) {
			H264Work *const work = &q->works[q->sent % H264_QUEUE_WORKS];
			pthread_mutex_unlock(&q->mutex);
			send(q, job, work);
			pthread_mutex_lock(&q->mutex);
			q->sent++;
			continue;
		}
		if (q->stopping && q->finished == q->begun)
			break;
		const double start = now_ms();
		if (q->finished != q->sent) {
			// The GPU doesn't wake anyone.
			pthread_mutex_unlock(&q->mutex);
			(void)xsdk_thread_sleep(1);
			pthread_mutex_lock(&q->mutex);
		} else {
			pthread_cond_wait(&q->changed, &q->mutex);
		}
		q->wait_ms += now_ms() - start;
	}
	pthread_mutex_unlock(&q->mutex);
	return NULL;
}

bool h264_queue_open(H264Queue *q, int width, int height, const H264QueueOptions *options)
{
	memset(q, 0, sizeof(*q));
	q->options = *options;
	if (options->pictures < 2 || options->pictures > H264_QUEUE_PICTURES)
		return false;
	bool good = pthread_mutex_init(&q->mutex, NULL) == 0 && pthread_cond_init(&q->changed, NULL) == 0 && h264_gpu_open(&q->gpu, width, height);
	for (int i = 0; good && i < options->pictures; i++)
		good = h264_gpu_open_records(&q->gpu, &q->jobs[i].records);
	for (int i = 0; good && i < H264_QUEUE_WORKS; i++)
		good = h264_gpu_open_work(&q->gpu, &q->works[i]);
	for (int i = 0; i < JX_PICTURES; i++) {
		q->surfaces[i].queue = q;
		q->surfaces[i].number = i;
	}
	q->recorder = (H264Recorder){ .magic = H264_RECORDER_MAGIC, .begin = begin, .number = number, .end = end, .opaque = q };
	good = good && pthread_create(&q->thread, NULL, run, q) == 0;
	q->running = good;
	if (good && options->hardware_thread >= 0)
		(void)xsdk_thread_place(xsdk_pthread_handle(q->thread), options->hardware_thread);
	if (!good)
		h264_queue_close(q);
	return good;
}

void h264_queue_attach(H264Queue *q, AVCodecContext *context)
{
	context->hwaccel_context = &q->recorder;
	context->get_buffer2 = get_buffer;
	context->thread_type = FF_THREAD_FRAME;
}

int h264_queue_wait(H264Queue *q, const AVFrame *frame)
{
	const H264Surface *const s = surface_of(q, frame);
	if (!s)
		return AVERROR(EINVAL);
	pthread_mutex_lock(&q->mutex);
	while (!s->done)
		pthread_cond_wait(&q->changed, &q->mutex);
	const int error = s->error;
	pthread_mutex_unlock(&q->mutex);
	return error;
}

void h264_queue_close(H264Queue *q)
{
	if (q->running) {
		pthread_mutex_lock(&q->mutex);
		q->stopping = true;
		pthread_cond_broadcast(&q->changed);
		pthread_mutex_unlock(&q->mutex);
		(void)pthread_join(q->thread, NULL);
	}
	for (int i = 0; i < H264_QUEUE_WORKS; i++)
		h264_gpu_close_work(&q->works[i]);
	for (int i = 0; i < H264_QUEUE_PICTURES; i++)
		h264_gpu_close_records(&q->jobs[i].records);
	h264_gpu_close(&q->gpu);
	pthread_cond_destroy(&q->changed);
	pthread_mutex_destroy(&q->mutex);
	q->running = false;
}
