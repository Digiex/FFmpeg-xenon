#include "check.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include <libavutil/bswap.h>
#include <libavutil/channel_layout.h>
#include <libavutil/cpu.h>
#include <libavutil/imgutils.h>
#include <libavutil/md5.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

double check_now(void)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

void check_hex(const uint8_t md5[16], char text[33])
{
	for (int i = 0; i < 16; i++)
		snprintf(text + 2 * i, 3, "%02x", md5[i]);
}

static int add_packet(CheckStream *stream, AVPacket *packet)
{
	if (stream->packet_count == stream->packet_capacity) {
		const int capacity = stream->packet_capacity ? stream->packet_capacity * 2 : 256;
		AVPacket **packets = av_realloc_array(stream->packets, capacity, sizeof(*packets));
		if (!packets)
			return AVERROR(ENOMEM);
		stream->packets = packets;
		stream->packet_capacity = capacity;
	}
	AVPacket *copy = av_packet_clone(packet);
	if (!copy)
		return AVERROR(ENOMEM);
	stream->packets[stream->packet_count++] = copy;
	return 0;
}

int check_load(const char *path, CheckClip *clip)
{
	memset(clip, 0, sizeof(*clip));
	const char *base = strrchr(path, '/');
	snprintf(clip->name, sizeof(clip->name), "%s", base ? base + 1 : path);
	AVFormatContext *format = NULL;
	int result = avformat_open_input(&format, path, NULL, NULL);
	if (result < 0)
		return result;
	result = avformat_find_stream_info(format, NULL);
	if (result < 0)
		goto done;
	const enum AVMediaType types[CHECK_MAX_STREAMS] = { AVMEDIA_TYPE_VIDEO, AVMEDIA_TYPE_AUDIO };
	for (int i = 0; i < CHECK_MAX_STREAMS; i++) {
		const int index = av_find_best_stream(format, types[i], -1, -1, NULL, 0);
		if (index < 0)
			continue;
		CheckStream *stream = &clip->streams[clip->stream_count++];
		stream->index = index;
		stream->type = types[i];
		stream->time_base = format->streams[index]->time_base;
		stream->parameters = avcodec_parameters_alloc();
		if (!stream->parameters) {
			result = AVERROR(ENOMEM);
			goto done;
		}
		avcodec_parameters_copy(stream->parameters, format->streams[index]->codecpar);
	}
	AVPacket *packet = av_packet_alloc();
	while ((result = av_read_frame(format, packet)) >= 0) {
		for (int i = 0; i < clip->stream_count; i++)
			if (packet->stream_index == clip->streams[i].index && (result = add_packet(&clip->streams[i], packet)) < 0)
				break;
		av_packet_unref(packet);
		if (result < 0)
			break;
	}
	av_packet_free(&packet);
	if (result == AVERROR_EOF)
		result = 0;
done:
	avformat_close_input(&format);
	return result;
}

void check_free(CheckClip *clip)
{
	for (int i = 0; i < clip->stream_count; i++) {
		CheckStream *stream = &clip->streams[i];
		for (int j = 0; j < stream->packet_count; j++)
			av_packet_free(&stream->packets[j]);
		av_freep(&stream->packets);
		avcodec_parameters_free(&stream->parameters);
	}
	clip->stream_count = 0;
}

// A frame's planes packed row after row without padding, as av_image_copy_to_buffer(align 1) and the framemd5 muxer
// see them; samples of more than 8 bits little-endian, as the PC's decoders give them (the console's, as yuv420p10be
// and the like, are big-endian).
static void hash_video(const AVFrame *frame, struct AVMD5 *total, uint8_t md5[16])
{
	static uint8_t swapped[16384];
	struct AVMD5 *own = av_md5_alloc();
	av_md5_init(own);
	const AVPixFmtDescriptor *descriptor = av_pix_fmt_desc_get(frame->format);
	int planes = 0;
	for (int i = 0; i < descriptor->nb_components; i++)
		if (descriptor->comp[i].plane + 1 > planes)
			planes = descriptor->comp[i].plane + 1;
	for (int plane = 0; plane < planes; plane++) {
		const int bytes = av_image_get_linesize(frame->format, frame->width, plane);
		const bool chroma = plane == 1 || plane == 2;
		const int rows = chroma ? AV_CEIL_RSHIFT(frame->height, descriptor->log2_chroma_h) : frame->height;
		for (int y = 0; y < rows; y++) {
			const uint8_t *row = frame->data[plane] + (ptrdiff_t)y * frame->linesize[plane];
			if ((descriptor->flags & AV_PIX_FMT_FLAG_BE) && descriptor->comp[0].depth > 8 &&
				bytes <= (int)sizeof(swapped)) {
				for (int i = 0; i + 1 < bytes; i += 2) {
					swapped[i] = row[i + 1];
					swapped[i + 1] = row[i];
				}
				row = swapped;
			}
			av_md5_update(own, row, bytes);
			av_md5_update(total, row, bytes);
		}
	}
	av_md5_final(own, md5);
	av_free(own);
}

typedef struct {
	SwrContext *swr;
	int16_t *buffer;
	int buffer_samples;
	int channels;
} AudioOut;

static int audio_out(AudioOut *out, const AVFrame *frame, const CheckOptions *options, struct AVMD5 *total,
	CheckResult *result)
{
	const int samples = swr_get_out_samples(out->swr, frame ? frame->nb_samples : 0);
	if (samples > out->buffer_samples) {
		av_freep(&out->buffer);
		out->buffer = av_malloc_array((size_t)samples * out->channels, sizeof(int16_t));
		if (!out->buffer)
			return AVERROR(ENOMEM);
		out->buffer_samples = samples;
	}
	uint8_t *destination = (uint8_t *)out->buffer;
	const int done = swr_convert(out->swr, &destination, samples, frame ? (const uint8_t **)frame->extended_data : NULL,
		frame ? frame->nb_samples : 0);
	if (done <= 0)
		return done;
	const int count = done * out->channels;
	result->samples += done;
	if (options->hash) {
#if AV_HAVE_BIGENDIAN
		for (int i = 0; i < count; i++) {
			const uint16_t swapped = av_bswap16((uint16_t)out->buffer[i]);
			av_md5_update(total, (const uint8_t *)&swapped, 2);
		}
#else
		av_md5_update(total, (const uint8_t *)out->buffer, count * 2);
#endif
	}
	if (options->on_pcm)
		options->on_pcm(options->pcm_context, out->buffer, count);
	return done;
}

int check_decode(const CheckClip *clip, int slot, const CheckOptions *options, CheckResult *result)
{
	memset(result, 0, sizeof(*result));
	const CheckStream *stream = &clip->streams[slot];
	const AVCodec *codec = avcodec_find_decoder(stream->parameters->codec_id);
	if (!codec) {
		snprintf(result->error, sizeof(result->error), "no decoder for %s",
			avcodec_get_name(stream->parameters->codec_id));
		return AVERROR_DECODER_NOT_FOUND;
	}
	// The fixed-point decoders, where FFmpeg has one: their output doesn't depend on the CPU's float rounding.
	if (options->bitexact && stream->type == AVMEDIA_TYPE_AUDIO) {
		const char *fixed = NULL;
		if (codec->id == AV_CODEC_ID_AAC)
			fixed = "aac_fixed";
		else if (codec->id == AV_CODEC_ID_AC3)
			fixed = "ac3_fixed";
		else if (codec->id == AV_CODEC_ID_MP3)
			fixed = "mp3";
		else if (codec->id == AV_CODEC_ID_MP2)
			fixed = "mp2";
		const AVCodec *found = fixed ? avcodec_find_decoder_by_name(fixed) : NULL;
		if (found)
			codec = found;
	}
	snprintf(result->codec, sizeof(result->codec), "%s", codec->name);
	AVCodecContext *context = avcodec_alloc_context3(codec);
	avcodec_parameters_to_context(context, stream->parameters);
	context->pkt_timebase = stream->time_base;
	context->thread_count = options->threads;
	context->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
	if (options->bitexact) {
		context->flags |= AV_CODEC_FLAG_BITEXACT;
		context->idct_algo = FF_IDCT_SIMPLE;
	}
	// DSP code picks its functions when the decoder opens, from the CPU flags as they are then.
	av_force_cpu_flags(options->altivec ? -1 : 0);
	int status = avcodec_open2(context, codec, NULL);
	av_force_cpu_flags(-1);
	if (status < 0) {
		snprintf(result->error, sizeof(result->error), "avcodec_open2: %s", av_err2str(status));
		avcodec_free_context(&context);
		return status;
	}
	result->active_thread_type = context->active_thread_type;
	result->thread_count = context->thread_count;
	struct AVMD5 *total = av_md5_alloc();
	av_md5_init(total);
	AVFrame *frame = av_frame_alloc();
	AudioOut audio = { 0 };
	int packet = 0;
	bool draining = false;
	while (status >= 0) {
		double start = check_now();
		if (!draining) {
			if (packet < stream->packet_count) {
				status = avcodec_send_packet(context, stream->packets[packet]);
				if (status == AVERROR(EAGAIN))
					status = 0;  // receive first, then send it again
				else
					packet++;
			} else {
				status = avcodec_send_packet(context, NULL);
				draining = true;
			}
			if (status < 0 && status != AVERROR_INVALIDDATA)
				break;
			status = 0;
		}
		for (;;) {
			const int received = avcodec_receive_frame(context, frame);
			result->seconds += check_now() - start;
			if (received == AVERROR(EAGAIN))
				break;
			if (received == AVERROR_EOF) {
				status = AVERROR_EOF;
				break;
			}
			if (received < 0) {
				status = received;
				break;
			}
			if (stream->type == AVMEDIA_TYPE_VIDEO) {
				if (result->frames == 0) {
					result->width = frame->width;
					result->height = frame->height;
					snprintf(result->pixel_format, sizeof(result->pixel_format), "%s",
						av_get_pix_fmt_name(frame->format));
				}
				if (options->hash && result->frames < CHECK_MAX_FRAMES)
					hash_video(frame, total, result->frame_md5[result->frames]);
				if (options->keep_first && !result->first)
					result->first = av_frame_clone(frame);
			} else {
				if (!audio.swr) {
					result->sample_rate = frame->sample_rate;
					result->channels = frame->ch_layout.nb_channels;
					audio.channels = result->channels;
					status = swr_alloc_set_opts2(&audio.swr, &frame->ch_layout, AV_SAMPLE_FMT_S16,
						frame->sample_rate, &frame->ch_layout, frame->format, frame->sample_rate, 0, NULL);
					if (status >= 0)
						status = swr_init(audio.swr);
					if (status < 0)
						break;
				}
				status = audio_out(&audio, frame, options, total, result);
				if (status < 0)
					break;
				status = 0;
			}
			result->frames++;
			av_frame_unref(frame);
			start = check_now();
		}
	}
	if (status == AVERROR_EOF) {
		status = 0;
		if (audio.swr)
			while ((status = audio_out(&audio, NULL, options, total, result)) > 0) {
			}
	}
	if (status < 0)
		snprintf(result->error, sizeof(result->error), "decoding: %s", av_err2str(status));
	av_md5_final(total, result->md5);
	av_free(total);
	av_freep(&audio.buffer);
	swr_free(&audio.swr);
	av_frame_free(&frame);
	avcodec_free_context(&context);
	return status < 0 ? status : 0;
}

int check_sws(const AVFrame *source, enum AVPixelFormat format, bool altivec, int iterations, uint8_t md5[16],
	double *seconds)
{
	av_force_cpu_flags(altivec ? -1 : 0);
	struct SwsContext *sws = sws_getContext(source->width, source->height, source->format, source->width,
		source->height, format, SWS_BILINEAR | SWS_BITEXACT | SWS_ACCURATE_RND, NULL, NULL, NULL);
	AVFrame *out = av_frame_alloc();
	int status = sws ? 0 : AVERROR(EINVAL);
	if (status == 0) {
		out->format = format;
		out->width = source->width;
		out->height = source->height;
		status = av_frame_get_buffer(out, 0);
	}
	*seconds = 0;
	for (int i = 0; status >= 0 && i < iterations; i++) {
		const double start = check_now();
		status = sws_scale(sws, (const uint8_t *const *)source->data, source->linesize, 0, source->height, out->data,
			out->linesize);
		*seconds += check_now() - start;
	}
	av_force_cpu_flags(-1);
	if (status >= 0) {
		struct AVMD5 *total = av_md5_alloc();
		av_md5_init(total);
		uint8_t frame_md5[16];
		hash_video(out, total, frame_md5);
		av_md5_final(total, md5);
		av_free(total);
		status = 0;
	}
	av_frame_free(&out);
	sws_freeContext(sws);
	return status;
}
