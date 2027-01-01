#include "hevc_queue.h"

#include <time.h>
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#include <sys/mman.h>
#endif

#include <xsdk/gpu.h>
#include <xsdk/kernel.h>
#include <xsdk/log.h>
#include <xsdk/thread.h>

#include "libavutil/buffer.h"
#include "libavutil/pixdesc.h"

enum {
	STARVED_MS = 5000,       // the caller waits for a frame and holds all the others: no longer than this
	LIST_DWORDS = 54,        // a block of 8x8 never needs more
#ifndef HEVC_LIST_START
	LIST_START = 24,         // and what there is at first: three films' pictures took up to 21
#else
	LIST_START = HEVC_LIST_START,  // the PC's tests make them grow
#endif
	TAKE_BYTES = 64 * 1024,
	MOST_NEEDED = 64,        // records in a row, hevc_recorder.h's
};

static const uint16_t CHUNK[HEVC_POOLS] = { 1024, 1024, 2048, 1024 };
static const uint8_t SIZES[HEVC_POOLS] = { sizeof(HevcUnit), sizeof(HevcTransform), sizeof(HevcCell), sizeof(HevcIntra) };
static const uint8_t EACH_BLOCK[HEVC_POOLS] = { 2, 6, 6, 5 };  // the most of 8x8 luma samples and their chroma

// What a frame's data point to, as FFmpeg wants something there: nothing is read or written.
static uint8_t nowhere[64] __attribute__((aligned(64)));

static double now_ms(void)
{
	struct timespec now;
	(void)clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec * 1000.0 + now.tv_nsec / 1e6;
}

static void lock_gpu(const HevcQueue *q)
{
	if (q->options.lock)
		q->options.lock(q->options.opaque);
}

static void unlock_gpu(const HevcQueue *q)
{
	if (q->options.unlock)
		q->options.unlock(q->options.opaque);
}

static HevcSurface *surface_of(const HevcQueue *q, const AVFrame *frame)
{
	HevcSurface *const s = frame->buf[0] ? av_buffer_get_opaque(frame->buf[0]) : NULL;
	return s >= q->surfaces && s < q->surfaces + HEVC_QUEUE_SURFACES ? (HevcSurface *)s : NULL;
}

// The frames' memory, the last thing a queue has, once the GPU is through with the commands so far, which may read it.
static void free_frames(HevcQueue *q)
{
	enum { LONGEST_MS = 1000 };
	const HevcQueueOptions options = q->options;
	if (q->frames[0]) {
		lock_gpu(q);
		const uint32_t fence = xsdk_gpu_fence();
		unlock_gpu(q);
		for (int i = 0; i < LONGEST_MS && !xsdk_gpu_fence_done(fence); i++)
			(void)xsdk_thread_sleep(1);
		if (!xsdk_gpu_fence_done(fence)) {
			xsdk_log_write("hevc_queue: the GPU doesn't finish: its frames' memory stays");
			return;
		}
	}
	for (int i = 0; i < HEVC_QUEUE_FRAMES; i++)
		if (q->frames[i])
			xsdk_gpu_free(q->frames[i]);
	pthread_cond_destroy(&q->changed);
	pthread_mutex_destroy(&q->mutex);
	if (options.closed)
		options.closed(options.opaque);
}

// With the mutex held. The GPU may still read or write the memory for earlier pictures: what takes it next comes after them in
// its commands.
static void let_go(HevcQueue *q, HevcSurface *s, int kind)
{
	if (--s->holds[kind])
		return;
	if (s->memory[kind] >= 0)
		q->used[kind][s->memory[kind]] = false;
	s->memory[kind] = -1;
	q->surfaces_used -= !s->holds[!kind];
	pthread_cond_broadcast(&q->changed);
}

static void release(HevcSurface *s, int kind)
{
	HevcQueue *const q = s->queue;
	pthread_mutex_lock(&q->mutex);
	let_go(q, s, kind);
	const bool last = !q->surfaces_used && q->orphaned;
	pthread_mutex_unlock(&q->mutex);
	if (last)
		free_frames(q);
}

static void release_shown(void *opaque, uint8_t *data)
{
	(void)data;
	release(opaque, HEVC_SHOWN);
}

static void release_reference(void *opaque, uint8_t *data)
{
	(void)data;
	release(opaque, HEVC_REFERENCE);
}

static int refuse(HevcQueue *q, int error)
{
	pthread_mutex_lock(&q->mutex);
	if (!q->refused)
		q->refused = error;
	pthread_mutex_unlock(&q->mutex);
	return error;
}

// The decoder's callbacks.

static int get_buffer(AVCodecContext *context, AVFrame *frame, int flags)
{
	const HEVCRecorder *const r = context->hwaccel_context;
	HevcQueue *const q = r->opaque;
	const AVPixFmtDescriptor *const format = av_pix_fmt_desc_get(frame->format);
	HevcSurface *s = NULL;
	(void)flags;
	if (!format || format->nb_components != 3 || format->log2_chroma_w != 1 || format->log2_chroma_h != 1)
		return refuse(q, AVERROR(ENOSYS));
	pthread_mutex_lock(&q->mutex);
	for (int i = 0; i < HEVC_QUEUE_SURFACES && !s; i++)
		if (!q->surfaces[i].holds[0] && !q->surfaces[i].holds[1])
			s = &q->surfaces[i];
	if (s) {
		s->holds[0] = s->holds[1] = 1;
		s->memory[0] = s->memory[1] = -1;
		s->done = true;
		s->error = AVERROR_INVALIDDATA;     // until it has been drawn
		q->surfaces_used++;
	}
	pthread_mutex_unlock(&q->mutex);
	if (!s)
		return refuse(q, AVERROR(ENOMEM));
	frame->buf[0] = av_buffer_create(nowhere, sizeof(nowhere), release_shown, s, 0);
	if (!frame->buf[0])
		release(s, HEVC_SHOWN);
	frame->buf[1] = av_buffer_create(nowhere, sizeof(nowhere), release_reference, s, 0);
	if (!frame->buf[1])
		release(s, HEVC_REFERENCE);
	if (!frame->buf[0] || !frame->buf[1])
		return AVERROR(ENOMEM);         // FFmpeg lets go of the other
	for (int c = 0; c < 3; c++) {
		frame->data[c] = nowhere;
		frame->linesize[c] = hevc_gpu_pitch(c ? (frame->width + 1) / 2 : frame->width);
	}
	frame->extended_data = frame->data;
	return 0;
}

static int number(void *opaque, const AVFrame *frame)
{
	const HevcSurface *const s = surface_of(opaque, frame);
	return s ? s->number : -1;
}

// Addresses without memory, which back_pool puts behind them from the start on: the films measured took up to about half.
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
static void *reserve(uint32_t bytes)
{
	void *const base = mmap(NULL, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	return base == MAP_FAILED ? NULL : base;
}

static bool back(void *base, uint32_t bytes)
{
	return !mprotect(base, bytes, PROT_READ | PROT_WRITE);
}

static void unreserve(HevcQueuePool *p)
{
	(void)munmap(p->data, p->bytes);
}
#else
static void *reserve(uint32_t bytes)
{
	void *base = NULL;
	return NT_SUCCESS(NtAllocateVirtualMemory(&base, &bytes, MEM_RESERVE, PAGE_READWRITE, 0)) ? base : NULL;
}

static bool back(void *base, uint32_t bytes)
{
	return NT_SUCCESS(NtAllocateVirtualMemory(&base, &bytes, MEM_COMMIT, PAGE_READWRITE, 0));
}

static void unreserve(HevcQueuePool *p)
{
	void *base = p->data;
	uint32_t bytes = 0;
	const NTSTATUS status = NtFreeVirtualMemory(&base, &bytes, MEM_RELEASE, 0);
	if (!NT_SUCCESS(status))
		xsdk_log_write("hevc_queue: records' memory isn't given back: 0x%08X", (unsigned)status);
}
#endif

// Memory behind a pool's first bytes, with the mutex held.
static bool back_pool(HevcQueuePool *p, uint32_t bytes)
{
	if (bytes <= p->taken)
		return true;
	const uint32_t end = (bytes + TAKE_BYTES - 1) & ~(uint32_t)(TAKE_BYTES - 1);
	if (!back((uint8_t *)p->data + p->taken, end - p->taken))
		return false;
	p->taken = end;
	return true;
}

static bool open_pool(HevcQueuePool *p, int kind, int blocks, int pictures)
{
	p->worst = (blocks * EACH_BLOCK[kind] + CHUNK[kind] - MOST_NEEDED) / (CHUNK[kind] - MOST_NEEDED + 1) + 1;
	// A picture and a half of the worst kind, which take many of any other; and a chunk for each.
	p->chunks = p->free_count = p->least_free = p->worst * 3 / 2 + pictures;
	p->bytes = ((uint32_t)p->chunks * CHUNK[kind] * SIZES[kind] + TAKE_BYTES - 1) & ~(uint32_t)(TAKE_BYTES - 1);
	p->taken = kind == HEVC_POOL_CELLS ? p->bytes : 0;
	p->data = kind == HEVC_POOL_CELLS ? (void *)xsdk_gpu_alloc(p->bytes) : reserve(p->bytes);
	p->free = malloc(p->chunks * sizeof(*p->free));
	for (int i = 0; p->free && i < p->chunks; i++)
		p->free[i] = p->chunks - 1 - i;  // the first ones first, and those given back before any new one
	return p->data && p->free;
}

static bool open_job(HevcQueue *q, HevcJob *job, const HevcHead *head)
{
	const int side = 1 << head->log2_ctb;
	const int blocks = ((head->width + side - 1) / side) * ((head->height + side - 1) / side);
	job->records.cells = q->pools[HEVC_POOL_CELLS].data;
	job->records.cell_bytes = (uint32_t)q->pools[HEVC_POOL_CELLS].chunks * CHUNK[HEVC_POOL_CELLS] * sizeof(HevcCell);
	job->records.edge_bytes = hevc_recorder_edges(head->width, head->height) * sizeof(HevcEdge);
	bool good = (job->records.edges = xsdk_gpu_alloc(job->records.edge_bytes)) && (job->slices = malloc(HEVC_RECORD_SLICES * sizeof(*job->slices)))
		&& (job->saos = malloc(blocks * sizeof(*job->saos)));
	for (int i = 0; good && i < HEVC_POOLS; i++)
		good = (job->spans[i] = malloc(q->pools[i].worst * sizeof(HxSpan)));
	return good;
}

// All the memory, by the stream's first picture.
static int open_all(HevcQueue *q, const HEVCRecorderPicture *p)
{
	const HevcHead *const head = &p->head;
	lock_gpu(q);
	bool good = hevc_gpu_open(&q->gpu, head->width, head->height, head->bits);
	unlock_gpu(q);
	if (!good)
		return AVERROR(ENOSYS);
	// One more than the stream needs, for those FFmpeg has given out and the caller hasn't fetched.
	const int least = p->buffering, reach = HEVC_GPU_REACH / q->gpu.frame_bytes;
	int slots = least + 1 > reach ? reach : least + 1;
	slots = slots > HEVC_QUEUE_SLOTS ? HEVC_QUEUE_SLOTS : slots;
	if (slots < least) {
		xsdk_log_write("hevc_queue: %d frames of %ux%u needed, %d in reach", least, head->width, head->height, slots);
		return AVERROR(ENOSYS);
	}
	while (slots >= least && !(q->references = xsdk_gpu_alloc(slots * q->gpu.frame_bytes + HEVC_GPU_BEYOND)))
		slots--;
	good = q->references;
	for (int i = 0; good && i < HEVC_POOLS; i++)
		good = open_pool(&q->pools[i], i, q->gpu.blocks, q->options.pictures);
	for (int i = 0; good && i < q->options.pictures; i++)
		good = open_job(q, &q->jobs[i], head);
	for (int i = 0; good && i < HEVC_QUEUE_WORKS; i++)
		good = hevc_gpu_open_work(&q->gpu, &q->works[i], q->gpu.blocks * LIST_START, q->gpu.blocks * LIST_DWORDS);
	if (!good) {
		xsdk_log_write("hevc_queue: no memory for %ux%u", head->width, head->height);
		return AVERROR(ENOMEM);
	}
	pthread_mutex_lock(&q->mutex);
	q->slots = slots;
	q->shown = q->gpu.shown;
	q->buffering = p->buffering;
	q->bits = head->bits;
	q->opened = true;
	pthread_mutex_unlock(&q->mutex);
	return 0;
}

static int begin(void *opaque, HEVCRecorderPicture *p)
{
	HevcQueue *const q = opaque;
	const HevcHead *const head = &p->head;
	// The lists don't take neighbours with gaps between them (HX_GAPS), which these streams have sooner or later.
	if (head->flags & HEVC_HEAD_CONSTRAINED)
		return refuse(q, AVERROR_PATCHWELCOME);
	int error = hevc_queue_refused(q);
	if (error)
		return error;
	// One call at a time, and the queue's thread has nothing before the first picture.
	if (!q->opened && (error = open_all(q, p)))
		return refuse(q, error);
	if (head->width != q->gpu.width || head->height != q->gpu.height || head->bits != q->gpu.bits || p->buffering > q->slots
		|| head->log2_ctb < 4)
		return refuse(q, AVERROR(ENOSYS));
	pthread_mutex_lock(&q->mutex);
	const double start = now_ms();
	while (q->begun - q->finished >= (unsigned)q->options.pictures)
		pthread_cond_wait(&q->changed, &q->mutex);
	q->begin_ms += now_ms() - start;
	HevcJob *const job = &q->jobs[q->begun % q->options.pictures];
	job->surface = p->number;
	job->ended = job->sent = false;
	job->error = 0;
	job->references = 0;
	memset(job->span_counts, 0, sizeof(job->span_counts));
	q->surfaces[p->number].done = false;
	q->surfaces[p->number].error = 0;
	q->surfaces[p->number].holds[0]++;
	q->surfaces[p->number].holds[1]++;
	q->begun++;
	pthread_mutex_unlock(&q->mutex);
	p->slices = job->slices;
	p->saos = job->saos;
	p->edges = (HevcEdge *)job->records.edges;
	for (int i = 0; i < HEVC_POOLS; i++)
		p->pools[i] = (HEVCRecorderPool){ q->pools[i].data, 0, 0 };
	p->user = job;
	return 0;
}

// Whether the picture may have another chunk. Those after the oldest that isn't parsed may hold all but worst between them, so
// that one always gets all it needs: the ones before it are parsed, and give theirs back.
static bool may_have_chunk(const HevcQueue *q, const HevcJob *job, int kind)
{
	const HevcQueuePool *const pool = &q->pools[kind];
	const HevcJob *oldest = NULL;
	int later = 0;
	for (unsigned i = q->finished; i != q->begun; i++) {
		const HevcJob *const other = &q->jobs[i % q->options.pictures];
		if (oldest)
			later += other->span_counts[kind];
		else if (!other->ended)
			oldest = other;
	}
	return pool->free_count && (oldest == job || later < pool->chunks - pool->worst);
}

static int more(void *opaque, HEVCRecorderPicture *p, int kind, int needed)
{
	HevcQueue *const q = opaque;
	HevcQueuePool *const pool = &q->pools[kind];
	HevcJob *const job = p->user;
	int *const count = &job->span_counts[kind];
	(void)needed;
	if (*count == pool->worst)
		return AVERROR_INVALIDDATA;
	if (*count)
		job->spans[kind][*count - 1].end = p->pools[kind].count;
	pthread_mutex_lock(&q->mutex);
	const double start = now_ms();
	while (!may_have_chunk(q, job, kind))
		pthread_cond_wait(&q->changed, &q->mutex);
	q->chunk_ms += now_ms() - start;
	const uint32_t first = pool->free[--pool->free_count] * (uint32_t)CHUNK[kind];
	if (pool->free_count < pool->least_free)
		pool->least_free = pool->free_count;
	job->spans[kind][(*count)++] = (HxSpan){ first, first };
	const bool backed = back_pool(pool, (first + CHUNK[kind]) * SIZES[kind]);
	pthread_mutex_unlock(&q->mutex);
	if (!backed) {
		p->pools[kind].count = p->pools[kind].limit = first;
		return AVERROR(ENOMEM);
	}
	p->pools[kind].count = first;
	p->pools[kind].limit = first + CHUNK[kind];
	return 0;
}

#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
// The PC, for the tests: the GPU takes a dword's upper half for the first of two coefficients.
static void order_cells(const HevcJob *job)
{
	for (int i = 0; i < job->span_counts[HEVC_POOL_CELLS]; i++)
		for (uint32_t n = job->spans[HEVC_POOL_CELLS][i].first * 8; n < job->spans[HEVC_POOL_CELLS][i].end * 8; n++)
			job->records.cells[n] = job->records.cells[n] << 16 | job->records.cells[n] >> 16;
}
#endif

static void end(void *opaque, int poc, const AVFrame *frame, const HEVCRecorderPicture *p)
{
	HevcQueue *const q = opaque;
	HevcJob *const job = p->user;
	uint64_t references = 0;
	(void)poc;
	(void)frame;
	if (job) {
		HxRecords *const r = &job->records.lists;
		for (int i = 0; i < HEVC_POOLS; i++)
			if (job->span_counts[i])
				job->spans[i][job->span_counts[i] - 1].end = p->pools[i].count;
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
		order_cells(job);
#endif
		static const uint8_t kinds[HX_SPANNED] = { HEVC_POOL_UNITS, HEVC_POOL_TRANSFORMS, HEVC_POOL_INTRAS };
		*r = (HxRecords){ .head = p->head, .slices = job->slices, .saos = (const HevcSao (*)[3])job->saos, .units = q->pools[HEVC_POOL_UNITS].data,
			.transforms = q->pools[HEVC_POOL_TRANSFORMS].data, .intras = q->pools[HEVC_POOL_INTRAS].data };
		for (int i = 0; i < HX_SPANNED; i++) {
			r->spans[i] = job->spans[kinds[i]];
			r->span_counts[i] = job->span_counts[kinds[i]];
		}
		// FFmpeg still has them all, but may not when the picture's turn comes.
		for (HxWalk w = { 0 }; !p->error && hx_walk(&w, r, HX_UNITS);)
			for (uint32_t n = w.first; n < w.end; n++)
				for (int list = 0; list < 2; list++)
					if (r->units[n].ref[list] != HEVC_NO_PICTURE)
						references |= 1ull << r->units[n].ref[list];
	}
	pthread_mutex_lock(&q->mutex);
	if (p->error && p->error != AVERROR_INVALIDDATA && !q->refused)
		q->refused = p->error;
	if (job) {
		for (int i = 0; i < HEVC_QUEUE_SURFACES; i++)
			q->surfaces[i].holds[HEVC_REFERENCE] += references >> i & 1;
		job->references = references;
		job->error = p->error;
		job->ended = true;
	} else {
		q->errors++;
		if (p->number >= 0 && p->number < HEVC_QUEUE_SURFACES)
			q->surfaces[p->number].error = p->error;
	}
	pthread_cond_broadcast(&q->changed);
	pthread_mutex_unlock(&q->mutex);
}

// The queue's thread.

// With the mutex held: what the GPU is done with, oldest first.
static void finish_pictures(HevcQueue *q)
{
	while (q->finished != q->sent) {
		HevcJob *const job = &q->jobs[q->finished % q->options.pictures];
		if (job->sent) {
			const HevcGpuWork *const w = &q->works[q->finished % HEVC_QUEUE_WORKS];
			if (!xsdk_gpu_fence_done(job->fence))
				return;
			const double ms = (xsdk_gpu_clock_value(w->clocks + 4 * (HEVC_GPU_CLOCKS - 1)) - xsdk_gpu_clock_value(w->clocks)) / 498750.0;
			q->gpu_ms += ms;
			q->most_gpu_ms = ms > q->most_gpu_ms ? ms : q->most_gpu_ms;
		}
		HevcSurface *const s = &q->surfaces[job->surface];
		q->errors += job->error != 0;
		s->error = job->error;
		s->done = true;
		let_go(q, s, HEVC_REFERENCE);
		let_go(q, s, HEVC_SHOWN);
		for (int i = 0; i < HEVC_POOLS; i++)
			for (int k = 0; k < job->span_counts[i]; k++)
				q->pools[i].free[q->pools[i].free_count++] = job->spans[i][k].first / CHUNK[i];
		q->finished++;
		pthread_cond_broadcast(&q->changed);
	}
}

static volatile uint32_t *memory_of(const HevcQueue *q, int slot)
{
	return q->references + slot * (q->gpu.frame_bytes / 4);
}

// With the mutex held: one that nobody uses, or -1. The 8-bit ones get their memory when they are first needed.
static int find_free(HevcQueue *q, int kind)
{
	const int count = kind == HEVC_SHOWN ? q->frame_limit : q->slots;
	for (int i = 0; i < count; i++) {
		if (q->used[kind][i])
			continue;
		if (kind == HEVC_REFERENCE || q->frames[i] || (q->frames[i] = xsdk_gpu_alloc(q->shown.bytes)))
			return i;
		xsdk_log_write("hevc_queue: memory for %d frames, no more", i);
		q->frame_limit = i;
		if (!i)
			q->refused = AVERROR(ENOMEM);
	}
	return -1;
}

static void take(HevcQueue *q, HevcSurface *s, int kind, int which)
{
	int used = 1;
	for (int i = 0; i < HEVC_QUEUE_FRAMES; i++)
		used += q->used[kind][i];
	q->most_used[kind] = used > q->most_used[kind] ? used : q->most_used[kind];
	q->used[kind][which] = true;
	s->memory[kind] = which;
}

// With the mutex held: the picture's own frame, and the ones it is made from. A reference that was never made, after damage, has
// another's in its place, or the picture fails.
static bool find_frames(HevcQueue *q, HevcJob *job)
{
	const int slot = find_free(q, HEVC_REFERENCE), frame = slot < 0 ? -1 : find_free(q, HEVC_SHOWN);
	int stand_in = -1;
	if (frame < 0)
		return false;
	for (int i = 0; i < HEVC_QUEUE_SURFACES; i++)
		if (job->references >> i & 1 && q->surfaces[i].memory[HEVC_REFERENCE] >= 0)
			stand_in = q->surfaces[i].memory[HEVC_REFERENCE];
	for (int i = 0; i < HEVC_QUEUE_SURFACES; i++) {
		if (!(job->references >> i & 1))
			continue;
		const int own = q->surfaces[i].memory[HEVC_REFERENCE];
		q->substitutes += own < 0;
		if (own < 0 && stand_in < 0)
			job->error = AVERROR_INVALIDDATA;
		else
			q->gpu.frames[i] = memory_of(q, own < 0 ? stand_in : own);
	}
	if (job->error)
		return true;
	take(q, &q->surfaces[job->surface], HEVC_REFERENCE, slot);
	take(q, &q->surfaces[job->surface], HEVC_SHOWN, frame);
	q->gpu.frames[job->surface] = memory_of(q, slot);
	q->gpu.show = q->frames[frame];
	return true;
}

static void send(HevcQueue *q, HevcJob *job, HevcGpuWork *work)
{
	const double start = now_ms();
	const int reason = hevc_gpu_prepare(&q->gpu, work, &job->records);
	const double prepared = now_ms();
	q->list_ms += prepared - start;
	q->most_list_ms = prepared - start > q->most_list_ms ? prepared - start : q->most_list_ms;
	if (reason) {
		// Nothing of damage: those after it would be made from a frame never written.
		xsdk_log_write("hevc_queue: a picture without lists: reason %d", reason);
		job->error = refuse(q, reason == HX_NO_MEMORY ? AVERROR(ENOMEM) : AVERROR_PATCHWELCOME);
		return;
	}
	lock_gpu(q);
	const bool skip = __atomic_load_n(&q->skip_filter, __ATOMIC_RELAXED);
	if (!hevc_gpu_draw(&q->gpu, work, &job->records, skip ? HEVC_GPU_ALL & ~HEVC_GPU_FILTER : HEVC_GPU_ALL))
		job->error = AVERROR_EXTERNAL;
	job->fence = xsdk_gpu_fence();
	unlock_gpu(q);
	job->sent = true;
	q->send_ms += now_ms() - prepared;
}

static void *run(void *opaque)
{
	HevcQueue *const q = opaque;
	double starved = 0, stuck = 0;  // since when there is no memory for the next picture, and since when the caller waits meanwhile, or 0
	pthread_mutex_lock(&q->mutex);
	for (;;) {
		finish_pictures(q);
		HevcJob *const job = &q->jobs[q->sent % q->options.pictures];
		bool ready = q->sent != q->begun && job->ended && q->sent - q->finished < HEVC_QUEUE_WORKS;
		if (ready && !job->error && q->stopping)
			job->error = AVERROR_EXIT;
		else if (ready && !job->error && q->refused)
			job->error = q->refused;
		if (ready && !job->error && !q->parse_alone && !find_frames(q, job)) {
			ready = false;
			starved = starved ? starved : now_ms();
			// A paused player holds frames for as long as it likes: only its waiting counts.
			stuck = !q->waiting ? 0 : stuck ? stuck : now_ms();
			if (stuck && now_ms() - stuck > STARVED_MS) {
				xsdk_log_write("hevc_queue: the caller holds all of %d frames", q->frame_limit);
				q->refused = AVERROR(ENOMEM);
				continue;
			}
		} else if (ready) {
			q->slot_ms += starved ? now_ms() - starved : 0;
			starved = stuck = 0;
		}
		if (ready) {
			if (!job->error && !q->parse_alone) {
				HevcGpuWork *const work = &q->works[q->sent % HEVC_QUEUE_WORKS];
				pthread_mutex_unlock(&q->mutex);
				send(q, job, work);
				pthread_mutex_lock(&q->mutex);
			}
			for (int i = 0; i < HEVC_QUEUE_SURFACES; i++)
				if (job->references >> i & 1)
					let_go(q, &q->surfaces[i], HEVC_REFERENCE);
			q->sent++;
			continue;
		}
		if (q->stopping && q->finished == q->begun)
			break;
		const double start = now_ms();
		if (q->finished != q->sent || starved) {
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

bool hevc_queue_open(HevcQueue *q, const HevcQueueOptions *options)
{
	memset(q, 0, sizeof(*q));
	q->options = *options;
	if (options->pictures < 2 || options->pictures > HEVC_QUEUE_PICTURES || options->frames < 2 || options->frames > HEVC_QUEUE_FRAMES)
		return false;
	q->frame_limit = options->frames;
	for (int i = 0; i < HEVC_QUEUE_SURFACES; i++)
		q->surfaces[i] = (HevcSurface){ .queue = q, .number = i, .memory = { -1, -1 } };
	q->recorder = (HEVCRecorder){ .magic = HEVC_RECORDER_MAGIC, .begin = begin, .more = more, .number = number, .end = end, .opaque = q };
	if (pthread_mutex_init(&q->mutex, NULL))
		return false;
	if (pthread_cond_init(&q->changed, NULL)) {
		pthread_mutex_destroy(&q->mutex);
		return false;
	}
	if (pthread_create(&q->thread, NULL, run, q)) {
		pthread_cond_destroy(&q->changed);
		pthread_mutex_destroy(&q->mutex);
		return false;
	}
	q->running = true;
	if (options->hardware_thread >= 0)
		(void)xsdk_thread_place(xsdk_pthread_handle(q->thread), options->hardware_thread);
	return true;
}

void hevc_queue_attach(HevcQueue *q, AVCodecContext *context)
{
	context->hwaccel_context = &q->recorder;
	context->get_buffer2 = get_buffer;
	context->thread_type = FF_THREAD_FRAME;
}

int hevc_queue_ahead(HevcQueue *q)
{
	pthread_mutex_lock(&q->mutex);
	const int ahead = q->frame_limit - q->buffering;
	pthread_mutex_unlock(&q->mutex);
	return ahead > 1 ? ahead : 1;
}

static uint8_t *plane_of(const HevcQueue *q, const HevcSurface *s, int c, uint32_t *pitch)
{
	*pitch = c ? q->shown.chroma_pitch : q->shown.luma_pitch;
	return (uint8_t *)q->frames[s->memory[HEVC_SHOWN]] + q->shown.planes[c];
}

int hevc_queue_wait(HevcQueue *q, AVFrame *frame)
{
	const HevcSurface *const s = surface_of(q, frame);
	if (!s)
		return AVERROR(EINVAL);
	pthread_mutex_lock(&q->mutex);
	q->waiting++;
	while (!s->done)
		pthread_cond_wait(&q->changed, &q->mutex);
	q->waiting--;
	const int error = s->error;
	pthread_mutex_unlock(&q->mutex);
	const bool first = frame->buf[1];
	av_buffer_unref(&frame->buf[1]);
	if (error || !first)
		return error;
	for (int c = 0; c < 3; c++) {
		// FFmpeg has moved the data by what it crops, in rows of linesize and samples of the stream's size.
		const ptrdiff_t cropped = frame->data[c] - nowhere;
		const int left = (int)(cropped % frame->linesize[c]) / (q->bits > 8 ? 2 : 1), above = (int)(cropped / frame->linesize[c]);
		const int border = c ? HX_CHROMA_ROWS : HX_PAD;
		uint32_t pitch;
		uint8_t *const plane = plane_of(q, s, c, &pitch);
		frame->data[c] = plane + (border + above) * pitch + border + left;
		frame->linesize[c] = pitch;
	}
	frame->format = AV_PIX_FMT_YUV420P;
	return 0;
}

bool hevc_queue_owns(HevcQueue *q, const AVFrame *frame, HevcQueuePlane planes[3])
{
	const HevcSurface *const s = surface_of(q, frame);
	if (!s || frame->buf[1] || s->memory[HEVC_SHOWN] < 0)
		return false;
	for (int c = 0; c < 3; c++) {
		uint32_t pitch;
		uint8_t *const plane = plane_of(q, s, c, &pitch);
		const int at = (int)(frame->data[c] - plane);
		planes[c] = (HevcQueuePlane){ (volatile uint32_t *)plane, pitch, c ? q->shown.chroma_rows : q->shown.luma_rows, at % (int)pitch, at / (int)pitch };
	}
	return true;
}

int hevc_queue_refused(HevcQueue *q)
{
	pthread_mutex_lock(&q->mutex);
	const int refused = q->refused;
	pthread_mutex_unlock(&q->mutex);
	return refused;
}

void hevc_queue_skip_filter(HevcQueue *q, bool skip)
{
	__atomic_store_n(&q->skip_filter, skip, __ATOMIC_RELAXED);
}

void hevc_queue_close(HevcQueue *q)
{
	if (!q->running)
		return;
	pthread_mutex_lock(&q->mutex);
	q->stopping = true;
	pthread_cond_broadcast(&q->changed);
	pthread_mutex_unlock(&q->mutex);
	(void)pthread_join(q->thread, NULL);
	q->running = false;
	for (int i = 0; i < HEVC_QUEUE_WORKS; i++)
		hevc_gpu_close_work(&q->works[i]);
	for (int i = 0; i < HEVC_QUEUE_PICTURES; i++) {
		HevcJob *const job = &q->jobs[i];
		if (job->records.edges)
			xsdk_gpu_free(job->records.edges);
		free(job->slices);
		free(job->saos);
		for (int k = 0; k < HEVC_POOLS; k++)
			free(job->spans[k]);
		memset(job, 0, sizeof(*job));
	}
	for (int i = 0; i < HEVC_POOLS; i++) {
		HevcQueuePool *const pool = &q->pools[i];
		if (pool->data && i != HEVC_POOL_CELLS)
			unreserve(pool);
		else if (pool->data)
			xsdk_gpu_free(pool->data);
		free(pool->free);
		pool->data = NULL;
		pool->free = NULL;
	}
	// The GPU is done with all of it. Freeing shaders changes what xsdk takes to be loaded.
	if (q->references)
		xsdk_gpu_free(q->references);
	q->references = NULL;
	lock_gpu(q);
	hevc_gpu_close(&q->gpu);
	unlock_gpu(q);
	pthread_mutex_lock(&q->mutex);
	q->orphaned = q->surfaces_used != 0;
	const bool last = !q->orphaned;
	pthread_mutex_unlock(&q->mutex);
	if (last)
		free_frames(q);
}
