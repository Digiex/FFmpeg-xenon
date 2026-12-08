// The console's half of the check, an xsdk title: decodes each clip in samples\ (list.txt names them) and compares
// the frames with the PC's decode of the same clips (<clip>.ref and <clip>.pcm from ffcheck_host), then times the
// decoders with and without AltiVec and threads. Everything goes to ffcheck.log beside the .xex.
//
// ffcheck.txt beside the .xex, if there, changes what runs, a setting a line:
//   verify 0|2|4   decodes checked against the PC: none, AltiVec with 6 threads and C with 1, or all four (default)
//   bench 0|1      the timed decodes (default 1)
//   repeat N       timed decodes of each clip and configuration; the fastest counts (default 1)
//   only TEXT      only clips whose name holds TEXT (may repeat)
//   http URL       a clip to demux over HTTP too, and compare packet by packet with the file of the same name in
//                  samples/ (serve the samples from the PC: python3 -m http.server -d <folder> 8000)
#include <malloc.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <libavutil/avutil.h>
#include <libavutil/cpu.h>
#include <libavutil/md5.h>
#include <libavutil/pixfmt.h>

#include "check.h"
#include "xsdk/kernel.h"
#include "xsdk/log.h"

enum {
	MAX_CLIPS = 64,
	MAX_ONLY = 8,
	THREADS = 6,  // Xenon's hardware threads
	SWS_ITERATIONS = 10,
	// The most an s16 sample of a float decoder may differ from the PC's (xsdk/README.md, "The checks").
	FLOAT_TOLERANCE = 2,
};

typedef struct {
	bool altivec;
	int threads;
	const char *label;
} Config;

static const Config configs[] = {
	{ false, 1, "C/1t" },
	{ true, 1, "AV/1t" },
	{ false, THREADS, "C/6t" },
	{ true, THREADS, "AV/6t" },
};
enum { CONFIGS = sizeof(configs) / sizeof(configs[0]) };

static struct {
	int verify;
	bool bench;
	int repeat;
	char only[MAX_ONLY][64];
	int only_count;
	char http[160];
} settings = { .verify = 4, .bench = true, .repeat = 1 };

static unsigned passed_count, failed_count;

static void check(bool passed, const char *format, ...) __attribute__((format(printf, 2, 3)));

static void check(bool passed, const char *format, ...)
{
	char text[256];
	va_list arguments;
	va_start(arguments, format);
	vsnprintf(text, sizeof(text), format, arguments);
	va_end(arguments);
	xsdk_log_write("%s: %s", passed ? "PASS" : "FAIL", text);
	passed_count += passed;
	failed_count += !passed;
}

// What the PC decoded: <clip>.ref.
typedef struct {
	char kind[8];
	char codec[32];
	int frames;
	char md5[33];
	char sws_md5[33];
	char (*frame_md5)[33];
	int frame_md5_count;
} RefStream;

typedef struct {
	RefStream streams[CHECK_MAX_STREAMS];
	int count;
} Ref;

static bool read_ref(const char *path, Ref *ref)
{
	memset(ref, 0, sizeof(*ref));
	FILE *file = fopen(path, "r");
	if (!file)
		return false;
	char line[256];
	RefStream *stream = NULL;
	while (fgets(line, sizeof(line), file)) {
		char kind[8];
		if (sscanf(line, "%7s", kind) != 1)
			continue;
		if (!strcmp(kind, "video") || !strcmp(kind, "audio")) {
			if (ref->count == CHECK_MAX_STREAMS)
				break;
			stream = &ref->streams[ref->count++];
			strcpy(stream->kind, kind);
			const char *frames = strstr(line, " frames ");
			const char *md5 = strstr(line, " md5 ");
			sscanf(line, "%*s %31s", stream->codec);
			if (frames)
				sscanf(frames, " frames %d", &stream->frames);
			if (md5)
				sscanf(md5, " md5 %32s", stream->md5);
			if (!strcmp(kind, "video"))
				stream->frame_md5 = calloc(CHECK_MAX_FRAMES, sizeof(*stream->frame_md5));
		} else if (!strcmp(kind, "f") && stream && stream->frame_md5 && stream->frame_md5_count < CHECK_MAX_FRAMES) {
			sscanf(line, "f %32s", stream->frame_md5[stream->frame_md5_count++]);
		} else if (!strcmp(kind, "sws") && stream) {
			sscanf(line, "sws bgra md5 %32s", stream->sws_md5);
		}
	}
	fclose(file);
	return true;
}

static void free_ref(Ref *ref)
{
	for (int i = 0; i < ref->count; i++)
		free(ref->streams[i].frame_md5);
}

static void *read_file(const char *path, size_t *size)
{
	FILE *file = fopen(path, "rb");
	if (!file)
		return NULL;
	fseek(file, 0, SEEK_END);
	*size = (size_t)ftell(file);
	fseek(file, 0, SEEK_SET);
	void *data = malloc(*size ? *size : 1);
	if (data && fread(data, 1, *size, file) != *size) {
		free(data);
		data = NULL;
	}
	fclose(file);
	return data;
}

// Compares decoded audio with the PC's, sample by sample.
typedef struct {
	const uint8_t *pcm;  // s16 little-endian
	size_t count;
	size_t at;
	int max_difference;
	size_t different;
} PcmCompare;

static void compare_pcm(void *context, const int16_t *samples, int count)
{
	PcmCompare *compare = context;
	for (int i = 0; i < count; i++, compare->at++) {
		if (compare->at >= compare->count) {
			compare->different++;
			continue;
		}
		const uint8_t *bytes = compare->pcm + compare->at * 2;
		const int16_t expected = (int16_t)(bytes[0] | bytes[1] << 8);
		const int difference = abs(samples[i] - expected);
		if (difference) {
			compare->different++;
			if (difference > compare->max_difference)
				compare->max_difference = difference;
		}
	}
}

static bool float_decoder(const char *codec)
{
	static const char *const names[] = { "vorbis", "opus", "eac3", "mp3float", "mp2float", "aac", "ac3", "wmav1", "wmav2", "wmapro", "dca" };
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if (!strcmp(codec, names[i]))
			return true;
	return false;
}

static CheckResult result;

// Memory: the title's free pages as the kernel counts them, every 5 ms on a thread of its own, so the peak counts the
// blocks newlib's malloc maps outside its heap (those of 256 KB and more: frames) as well as the heap. The heap keeps
// what it commits, so a clip's peak is above what the clips before it left committed, not above the start. Xenia's
// count only guesses (xsdk's CLAUDE.md); the console's is the one to quote.
// malloc's own count, in use in its heap plus the blocks it mapped, works in Xenia too.
static volatile uint32_t fewest_free_pages = UINT32_MAX;
static volatile size_t most_malloc_bytes;
static volatile bool sampling = true;
static uint32_t start_free_pages;

static uint32_t free_pages(void)
{
	MM_QUERY_STATISTICS_RESULT statistics = { .size = sizeof(statistics) };
	return NT_SUCCESS(MmQueryStatistics(&statistics)) ? statistics.title.available_pages : 0;
}

static size_t malloc_bytes(void)
{
	const struct mallinfo info = mallinfo();
	return info.uordblks + info.hblkhd;
}

static void *sample_memory(void *unused)
{
	(void)unused;
	while (sampling) {
		const uint32_t pages = free_pages();
		if (pages && pages < fewest_free_pages)
			fewest_free_pages = pages;
		const size_t bytes = malloc_bytes();
		if (bytes > most_malloc_bytes)
			most_malloc_bytes = bytes;
		const struct timespec wait = { .tv_nsec = 5000000 };
		nanosleep(&wait, NULL);
	}
	return NULL;
}

static void log_memory(const char *when)
{
	const uint32_t now = free_pages();
	xsdk_log_write("memory %s: malloc peak %.1f MB; kernel: peak %u MB in use above the start, %u MB now, %u MB free",
		when, most_malloc_bytes / 1048576.0, (unsigned)((start_free_pages - fewest_free_pages) / 256),
		(unsigned)((start_free_pages - now) / 256), (unsigned)(now / 256));
	fewest_free_pages = now;
	most_malloc_bytes = malloc_bytes();
}

static const char *thread_type(int type)
{
	return type & FF_THREAD_FRAME ? "frame" : type & FF_THREAD_SLICE ? "slice" : "none";
}

// The bench lines, again at the end as one table.
static char table[MAX_CLIPS * 2][160];
static int table_rows;

static void verify_video(const CheckClip *clip, int slot, const RefStream *ref)
{
	for (int c = 0; c < CONFIGS; c++) {
		if (settings.verify == 2 && c != 0 && c != 3)
			continue;
		const CheckOptions options = {
			.threads = configs[c].threads, .altivec = configs[c].altivec, .bitexact = true, .hash = true,
			.keep_first = true,
		};
		const int status = check_decode(clip, slot, &options, &result);
		char md5[33];
		check_hex(result.md5, md5);
		int first_bad = -1;
		for (int i = 0; i < result.frames && i < ref->frame_md5_count; i++) {
			char frame[33];
			check_hex(result.frame_md5[i], frame);
			if (strcmp(frame, ref->frame_md5[i])) {
				first_bad = i;
				break;
			}
		}
		const bool same = status == 0 && result.frames == ref->frames && !strcmp(md5, ref->md5);
		if (!same)
			xsdk_log_write("  %s %s: %d frames (PC %d), md5 %s (PC %s), first frame that differs %d%s%s", clip->name,
				configs[c].label, result.frames, ref->frames, md5, ref->md5, first_bad, result.error[0] ? ", " : "",
				result.error);
		check(same, "%s video %s %dx%d %s: %d frames as the PC decodes them (threads: %d, %s)", clip->name,
			result.codec, result.width, result.height, configs[c].label, result.frames, result.thread_count,
			thread_type(result.active_thread_type));
		if (result.first && ref->sws_md5[0]) {
			uint8_t sws[16];
			double seconds;
			const int sws_status = check_sws(result.first, AV_PIX_FMT_BGRA, configs[c].altivec, 1, sws, &seconds);
			check_hex(sws, md5);
			check(sws_status == 0 && !strcmp(md5, ref->sws_md5), "%s swscale %s to bgra (%s) as on the PC",
				clip->name, result.pixel_format, configs[c].altivec ? "AltiVec" : "C");
		}
		av_frame_free(&result.first);
	}
}

static void verify_audio(const CheckClip *clip, int slot, const RefStream *ref, const char *pcm_path)
{
	size_t size = 0;
	uint8_t *pcm = read_file(pcm_path, &size);
	for (int c = 0; c < 2; c++) {
		const bool altivec = c == 1;
		PcmCompare compare = { .pcm = pcm, .count = size / 2 };
		const CheckOptions options = {
			.threads = 1, .altivec = altivec, .bitexact = true, .hash = true,
			.on_pcm = pcm ? compare_pcm : NULL, .pcm_context = &compare,
		};
		const int status = check_decode(clip, slot, &options, &result);
		char md5[33];
		check_hex(result.md5, md5);
		const bool exact = status == 0 && !strcmp(md5, ref->md5) && result.frames == ref->frames;
		const bool close = status == 0 && pcm && compare.at == compare.count &&
			compare.max_difference <= FLOAT_TOLERANCE && float_decoder(result.codec);
		if (!exact)
			xsdk_log_write("  %s %s: %d frames (PC %d), %u samples differ, by %d at most%s%s", clip->name,
				altivec ? "AltiVec" : "C", result.frames, ref->frames, (unsigned)compare.different,
				compare.max_difference, result.error[0] ? ", " : "", result.error);
		check(exact || close, "%s audio %s %d Hz %d ch (%s): %s", clip->name, result.codec, result.sample_rate,
			result.channels, altivec ? "AltiVec" : "C",
			exact ? "bit-exact with the PC" : close ? "within the float tolerance of the PC" : "differs from the PC");
	}
	free(pcm);
}

static void bench(const CheckClip *clip, int slot)
{
	const bool video = clip->streams[slot].type == AVMEDIA_TYPE_VIDEO;
	double rate[CONFIGS] = { 0 };
	double peak_mb[2] = { 0 };  // malloc's peak, 1 thread and 6
	int frames = 0, width = 0, height = 0;
	char codec[32] = "";
	double audio_seconds = 0;
	for (int c = 0; c < CONFIGS; c++) {
		if (!video && configs[c].threads != 1)
			continue;
		for (int r = 0; r < settings.repeat; r++) {
			const CheckOptions options = { .threads = configs[c].threads, .altivec = configs[c].altivec };
			const size_t before = malloc_bytes();
			most_malloc_bytes = before;
			const int status = check_decode(clip, slot, &options, &result);
			const double used = (most_malloc_bytes - before) / 1048576.0;
			if (used > peak_mb[configs[c].threads != 1])
				peak_mb[configs[c].threads != 1] = used;
			if (status < 0 || result.seconds <= 0)
				continue;
			const double value = video ? result.frames / result.seconds
			                           : (double)result.samples / result.sample_rate / result.seconds;
			if (value > rate[c])
				rate[c] = value;
			frames = result.frames;
			width = result.width;
			height = result.height;
			audio_seconds = result.sample_rate ? (double)result.samples / result.sample_rate : 0;
			snprintf(codec, sizeof(codec), "%s", result.codec);
		}
	}
	char *row = table[table_rows < MAX_CLIPS * 2 ? table_rows++ : table_rows - 1];
	if (video)
		snprintf(row, sizeof(table[0]), "| %s | %s | %dx%d | %d | %.1f | %.1f | %.1f | %.1f | %.0f | %.0f |", clip->name,
			codec, width, height, frames, rate[0], rate[1], rate[2], rate[3], peak_mb[0], peak_mb[1]);
	else
		snprintf(row, sizeof(table[0]), "| %s | %s | audio %.1f s | %d | %.1fx | %.1fx | | | %.1f | |", clip->name,
			codec, audio_seconds, frames, rate[0], rate[1], peak_mb[0]);
	xsdk_log_write("bench %s", row);
}

static void bench_sws(const CheckClip *clip, int slot)
{
	const CheckOptions options = { .threads = 1, .altivec = true, .keep_first = true };
	if (check_decode(clip, slot, &options, &result) < 0 || !result.first)
		return;
	double fps[2] = { 0 };
	for (int c = 0; c < 2; c++) {
		uint8_t md5[16];
		double seconds = 0;
		if (check_sws(result.first, AV_PIX_FMT_BGRA, c == 1, SWS_ITERATIONS, md5, &seconds) == 0 && seconds > 0)
			fps[c] = SWS_ITERATIONS / seconds;
	}
	xsdk_log_write("bench swscale %s %dx%d to bgra: C %.1f fps, AltiVec %.1f fps", result.pixel_format,
		result.width, result.height, fps[0], fps[1]);
	av_frame_free(&result.first);
}

static void read_settings(void)
{
	FILE *file = fopen("ffcheck.txt", "r");
	if (!file)
		return;
	char line[256];
	while (fgets(line, sizeof(line), file)) {
		char key[16], value[160];
		if (sscanf(line, "%15s %159s", key, value) != 2)
			continue;
		if (!strcmp(key, "verify"))
			settings.verify = atoi(value);
		else if (!strcmp(key, "bench"))
			settings.bench = atoi(value) != 0;
		else if (!strcmp(key, "repeat"))
			settings.repeat = atoi(value) > 0 ? atoi(value) : 1;
		else if (!strcmp(key, "http"))
			snprintf(settings.http, sizeof(settings.http), "%s", value);
		else if (!strcmp(key, "only") && settings.only_count < MAX_ONLY)
			snprintf(settings.only[settings.only_count++], sizeof(settings.only[0]), "%.63s", value);
	}
	fclose(file);
}

// Every packet's stream, size and bytes, in order.
static void hash_packets(const CheckClip *clip, uint8_t md5[16], int *packets)
{
	struct AVMD5 *total = av_md5_alloc();
	av_md5_init(total);
	*packets = 0;
	for (int i = 0; i < clip->stream_count; i++)
		for (int j = 0; j < clip->streams[i].packet_count; j++) {
			const AVPacket *packet = clip->streams[i].packets[j];
			av_md5_update(total, packet->data, packet->size);
			(*packets)++;
		}
	av_md5_final(total, md5);
	av_free(total);
}

static void check_http(const char *url)
{
	const char *name = strrchr(url, '/');
	char path[192];
	snprintf(path, sizeof(path), "samples/%s", name ? name + 1 : url);
	CheckClip local, remote;
	const double start = check_now();
	const int status = check_load(url, &remote);
	const double seconds = check_now() - start;
	if (status < 0) {
		check(false, "%s demuxes over HTTP: %s", url, av_err2str(status));
		return;
	}
	if (check_load(path, &local) < 0) {
		check(false, "%s demuxes", path);
		check_free(&remote);
		return;
	}
	uint8_t local_md5[16], remote_md5[16];
	int local_packets, remote_packets;
	hash_packets(&local, local_md5, &local_packets);
	hash_packets(&remote, remote_md5, &remote_packets);
	check(local_packets == remote_packets && !memcmp(local_md5, remote_md5, 16),
		"%s demuxes over HTTP as from the file: %d packets (%.2f s)", url, remote_packets, seconds);
	check_free(&local);
	check_free(&remote);
}

static bool wanted(const char *name)
{
	if (!settings.only_count)
		return true;
	for (int i = 0; i < settings.only_count; i++)
		if (strstr(name, settings.only[i]))
			return true;
	return false;
}

int main(void)
{
	read_settings();
	xsdk_log_write("ffcheck: FFmpeg %s, CPU flags 0x%x, %d CPUs; verify %d, bench %d, repeat %d", av_version_info(),
		(unsigned)av_get_cpu_flags(), av_cpu_count(), settings.verify, settings.bench, settings.repeat);
	start_free_pages = fewest_free_pages = free_pages();
	xsdk_log_write("memory at start: %u MB free", (unsigned)(start_free_pages / 256));
	pthread_t sampler;
	pthread_create(&sampler, NULL, sample_memory, NULL);
	if (settings.http[0]) {
		avformat_network_init();
		check_http(settings.http);
	}
	FILE *list = fopen("samples/list.txt", "r");
	if (!list) {
		check(false, "samples/list.txt opens");
		xsdk_log_write("checks: %u passed, %u failed", passed_count, failed_count);
		return 1;
	}
	char line[128];
	while (fgets(line, sizeof(line), list)) {
		char name[96];
		if (sscanf(line, "%95s", name) != 1 || name[0] == '#' || !wanted(name))
			continue;
		char path[160];
		snprintf(path, sizeof(path), "samples/%s", name);
		CheckClip clip;
		const double start = check_now();
		const int status = check_load(path, &clip);
		check(status >= 0 && clip.stream_count > 0, "%s demuxes (%.2f s)", name, check_now() - start);
		if (status < 0)
			continue;
		snprintf(path, sizeof(path), "samples/%s.ref", name);
		Ref ref;
		const bool have_ref = read_ref(path, &ref);
		check(have_ref && ref.count == clip.stream_count, "%s has the PC's decode of its %d streams", name,
			clip.stream_count);
		for (int slot = 0; slot < clip.stream_count && have_ref && slot < ref.count; slot++) {
			const bool video = clip.streams[slot].type == AVMEDIA_TYPE_VIDEO;
			if (settings.verify) {
				if (video) {
					verify_video(&clip, slot, &ref.streams[slot]);
				} else {
					snprintf(path, sizeof(path), "samples/%s.pcm", name);
					verify_audio(&clip, slot, &ref.streams[slot], path);
				}
			}
			if (settings.bench) {
				bench(&clip, slot);
				if (video)
					bench_sws(&clip, slot);
			}
		}
		if (have_ref)
			free_ref(&ref);
		check_free(&clip);
		log_memory(name);
	}
	fclose(list);
	if (table_rows) {
		xsdk_log_write("table: video in frames a second, audio in times real time; MB: malloc's peak while decoding");
		xsdk_log_write("| clip | decoder | size | frames | C, 1 thread | AltiVec, 1 thread | C, 6 threads | "
			"AltiVec, 6 threads | MB, 1 thread | MB, 6 threads |");
		xsdk_log_write("|---|---|---|---|---|---|---|---|---|---|");
		for (int i = 0; i < table_rows; i++)
			xsdk_log_write("%s", table[i]);
	}
	sampling = false;
	pthread_join(sampler, NULL);
	xsdk_log_write("checks: %u passed, %u failed", passed_count, failed_count);
	return failed_count ? 1 : 0;
}
