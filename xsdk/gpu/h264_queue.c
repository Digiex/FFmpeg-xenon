#include "h264_queue.h"

#include <time.h>

#include <xsdk/gpu.h>
#include <xsdk/kernel.h>
#include <xsdk/log.h>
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

// The frames' memory, the last thing a queue has, once the GPU is through with the commands so far, which may read it.
static void free_frames(H264Queue *q)
{
	enum { LONGEST_MS = 1000 };
	const H264QueueOptions options = q->options;
	if (options.lock)
		options.lock(options.opaque);
	const uint32_t fence = xsdk_gpu_fence();
	if (options.unlock)
		options.unlock(options.opaque);
	for (int i = 0; i < LONGEST_MS && !xsdk_gpu_fence_done(fence); i++)
		(void)xsdk_thread_sleep(1);
	if (!xsdk_gpu_fence_done(fence)) {
		xsdk_log_write("h264_queue: the GPU doesn't finish: its frames' memory stays");
		return;
	}
	// Freeing shaders changes what xsdk takes to be loaded.
	if (options.lock)
		options.lock(options.opaque);
	h264_gpu_close(&q->gpu);
	if (options.unlock)
		options.unlock(options.opaque);
	pthread_cond_destroy(&q->changed);
	pthread_mutex_destroy(&q->mutex);
	if (options.closed)
		options.closed(options.opaque);
}

static void release(void *opaque, uint8_t *data)
{
	H264Surface *const s = opaque;
	H264Queue *const q = s->queue;
	(void)data;
	pthread_mutex_lock(&q->mutex);
	// The GPU may still read or write it for earlier pictures: what takes it next comes after them in its commands.
	s->used = false;
	const bool last = --q->surfaces_used == 0 && q->orphaned;
	pthread_mutex_unlock(&q->mutex);
	if (last)
		free_frames(q);
}

static int refuse(H264Queue *q, int error)
{
	pthread_mutex_lock(&q->mutex);
	if (!q->refused)
		q->refused = error;
	pthread_mutex_unlock(&q->mutex);
	return error;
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
		return refuse(q, AVERROR(ENOSYS));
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
		return refuse(q, AVERROR(ENOMEM));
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
		return refuse(q, AVERROR(ENOSYS));
	pthread_mutex_lock(&q->mutex);
	const double start = now_ms();
	while (q->begun - q->finished >= (unsigned)q->options.pictures)
		pthread_cond_wait(&q->changed, &q->mutex);
	q->begin_ms += now_ms() - start;
	H264Job *const job = &q->jobs[q->begun++ % q->options.pictures];
	job->surface = p->number;
	job->ended = job->sent = false;
	job->error = 0;
	job->chunk = -1;
	job->chunks = 0;
	q->surfaces[p->number].done = false;
	pthread_mutex_unlock(&q->mutex);
	p->head = &job->records.head;
	p->slices = job->records.slices;
	p->mbs = job->records.mbs;
	p->cells = job->records.cells;
	p->fines = job->records.fines;
	p->slice_limit = job->records.slice_limit;
	p->fine_limit = job->records.fine_limit;
	p->cell_limit = 0;  // more's
	p->user = job;
	return 0;
}

// The picture's own memory: no other thread has it while it's being parsed.
static int grow(void *opaque, H264RecorderPicture *p, int fines)
{
	H264Queue *const q = opaque;
	H264Job *const job = p->user;
	if (!h264_gpu_grow_records(&q->gpu, &job->records, !fines, fines))
		return AVERROR(ENOMEM);
	p->slices = job->records.slices;
	p->fines = job->records.fines;
	p->slice_limit = job->records.slice_limit;
	p->fine_limit = job->records.fine_limit;
	return 0;
}

// Whether the picture may have another chunk. Those after the oldest that isn't parsed may hold all but worst_chunks
// between them, so that one always gets all it needs: the ones before it are parsed, and give theirs back.
static bool may_have_chunk(const H264Queue *q, const H264Job *job)
{
	const H264Job *oldest = NULL;
	int later = 0;
	for (unsigned i = q->finished; i != q->begun; i++) {
		const H264Job *const other = &q->jobs[i % q->options.pictures];
		if (oldest)
			later += other->chunks;
		else if (!other->ended)
			oldest = other;
	}
	return q->free_chunks && (oldest == job || later < q->gpu.cell_limit / H264_QUEUE_CHUNK - q->worst_chunks);
}

static int more(void *opaque, H264RecorderPicture *p)
{
	H264Queue *const q = opaque;
	H264Job *const job = p->user;
	pthread_mutex_lock(&q->mutex);
	const double start = now_ms();
	while (!may_have_chunk(q, job))
		pthread_cond_wait(&q->changed, &q->mutex);
	q->chunk_ms += now_ms() - start;
	job->chunks++;
	q->all_chunks++;
	const int chunk = q->free_chunk;
	q->free_chunk = q->next_chunk[chunk];
	if (--q->free_chunks < q->least_free_chunks)
		q->least_free_chunks = q->free_chunks;
	q->next_chunk[chunk] = job->chunk;
	job->chunk = chunk;
	pthread_mutex_unlock(&q->mutex);
	p->cell_count = chunk * H264_QUEUE_CHUNK;
	p->cell_limit = p->cell_count + H264_QUEUE_CHUNK;
	return 0;
}

static void end(void *opaque, int number, int poc, const AVFrame *frame, const H264RecorderPicture *p)
{
	H264Queue *const q = opaque;
	H264Job *const job = p->user;
	(void)poc;
	(void)frame;
	pthread_mutex_lock(&q->mutex);
	if (p->error && p->error != AVERROR_INVALIDDATA && !q->refused)
		q->refused = p->error;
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
		while (job->chunk >= 0) {
			const int chunk = job->chunk;
			job->chunk = q->next_chunk[chunk];
			q->next_chunk[chunk] = q->free_chunk;
			q->free_chunk = chunk;
			q->free_chunks++;
		}
		q->finished++;
		pthread_cond_broadcast(&q->changed);
	}
}

static void send(H264Queue *q, H264Job *job, H264Work *work)
{
	const double start = now_ms();
	const int reason = job->error ? 0 : h264_gpu_prepare(&q->gpu, work, &job->records);
	if (reason)
		job->error = reason < 0 ? refuse(q, AVERROR(ENOMEM)) : AVERROR_INVALIDDATA;
	const double prepared = now_ms();
	q->list_ms += prepared - start;
	if (job->error)
		return;
	if (q->options.lock)
		q->options.lock(q->options.opaque);
	if (!h264_gpu_draw(&q->gpu, work, &job->records, q->skip_filter ? H264_GPU_ALL & ~H264_GPU_FILTER : H264_GPU_ALL))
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
	// Two and a half pictures of the worst kind, which take many of any other; and a chunk for each at least.
	const int worst = (q->gpu.count * JX_CELLS_PER_MB) / (H264_QUEUE_CHUNK - JX_CELLS_PER_MB) + 1;
	const int chunks = worst * 5 / 2 + options->pictures;
	good = good && chunks <= H264_QUEUE_CHUNKS;
	q->gpu.cell_limit = chunks * H264_QUEUE_CHUNK;
	good = good && (q->cells = h264_gpu_alloc_cells(&q->gpu));
	for (int i = 0; i < H264_QUEUE_CHUNKS; i++)
		q->next_chunk[i] = i + 1;
	q->free_chunks = q->least_free_chunks = chunks;
	q->worst_chunks = worst;
	for (int i = 0; good && i < options->pictures; i++)
		good = h264_gpu_open_records(&q->gpu, &q->jobs[i].records, q->cells);
	for (int i = 0; good && i < H264_QUEUE_WORKS; i++)
		good = h264_gpu_open_work(&q->gpu, &q->works[i]);
	for (int i = 0; i < JX_PICTURES; i++) {
		q->surfaces[i].queue = q;
		q->surfaces[i].number = i;
	}
	q->recorder = (H264Recorder){ .magic = H264_RECORDER_MAGIC, .begin = begin, .more = more, .grow = grow, .number = number, .end = end, .opaque = q };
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

int h264_queue_refused(H264Queue *q)
{
	pthread_mutex_lock(&q->mutex);
	const int refused = q->refused;
	pthread_mutex_unlock(&q->mutex);
	return refused;
}

bool h264_queue_owns(const H264Queue *q, const AVFrame *frame, volatile uint32_t **memory)
{
	const H264Surface *const s = surface_of(q, frame);
	if (s)
		*memory = q->gpu.frames[s->number];
	return s != NULL;
}

void h264_queue_skip_filter(H264Queue *q, bool skip)
{
	__atomic_store_n(&q->skip_filter, skip, __ATOMIC_RELAXED);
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
	xsdk_gpu_free((volatile uint32_t *)q->cells);
	q->cells = NULL;
	q->running = false;
	pthread_mutex_lock(&q->mutex);
	q->orphaned = q->surfaces_used != 0;
	const bool last = !q->orphaned;
	pthread_mutex_unlock(&q->mutex);
	if (last)
		free_frames(q);
}
