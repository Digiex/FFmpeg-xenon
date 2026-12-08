// The PC's half of the check: decodes each clip with this tree's FFmpeg built for the PC (C code only, no x86 asm)
// and writes what the console must match: <clip>.ref (frame counts and MD5s, xsdk/tests/README.md has the format)
// and, for audio, <clip>.pcm (the samples as s16 little-endian, for decoders whose output is float).
//
//   ffcheck_host <samples folder> <out folder>
// The samples folder has list.txt, one clip's file name a line.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "check.h"

static void write_pcm(void *context, const int16_t *samples, int count)
{
	FILE *file = context;
	for (int i = 0; i < count; i++) {
		const uint16_t sample = (uint16_t)samples[i];
		const uint8_t bytes[2] = { sample & 0xFF, sample >> 8 };
		fwrite(bytes, 1, 2, file);
	}
}

static CheckResult result;

int main(int argc, char **argv)
{
	if (argc != 3) {
		fprintf(stderr, "usage: %s <samples folder> <out folder>\n", argv[0]);
		return 2;
	}
	char path[1024];
	snprintf(path, sizeof(path), "%s/list.txt", argv[1]);
	FILE *list = fopen(path, "r");
	if (!list) {
		perror(path);
		return 1;
	}
	int failures = 0;
	char line[256];
	while (fgets(line, sizeof(line), list)) {
		line[strcspn(line, "\r\n")] = 0;
		if (!line[0] || line[0] == '#')
			continue;
		char name[256];
		sscanf(line, "%255s", name);
		snprintf(path, sizeof(path), "%s/%s", argv[1], name);
		CheckClip clip;
		if (check_load(path, &clip) < 0) {
			fprintf(stderr, "%s: can't demux\n", name);
			failures++;
			continue;
		}
		snprintf(path, sizeof(path), "%s/%s.ref", argv[2], name);
		FILE *ref = fopen(path, "w");
		for (int slot = 0; slot < clip.stream_count; slot++) {
			FILE *pcm = NULL;
			if (clip.streams[slot].type == AVMEDIA_TYPE_AUDIO) {
				snprintf(path, sizeof(path), "%s/%s.pcm", argv[2], name);
				pcm = fopen(path, "wb");
			}
			const CheckOptions options = {
				.threads = 1, .altivec = true, .bitexact = true, .hash = true,
				.on_pcm = pcm ? write_pcm : NULL, .pcm_context = pcm, .keep_first = true,
			};
			if (check_decode(&clip, slot, &options, &result) < 0) {
				fprintf(stderr, "%s: %s\n", name, result.error);
				failures++;
			}
			char hex[33];
			check_hex(result.md5, hex);
			if (clip.streams[slot].type == AVMEDIA_TYPE_VIDEO) {
				fprintf(ref, "video %s %dx%d %s frames %d md5 %s\n", result.codec, result.width, result.height,
					result.pixel_format, result.frames, hex);
				for (int i = 0; i < result.frames && i < CHECK_MAX_FRAMES; i++) {
					check_hex(result.frame_md5[i], hex);
					fprintf(ref, "f %s\n", hex);
				}
				uint8_t md5[16];
				double seconds;
				if (result.first && check_sws(result.first, AV_PIX_FMT_BGRA, true, 1, md5, &seconds) == 0) {
					check_hex(md5, hex);
					fprintf(ref, "sws bgra md5 %s\n", hex);
				}
				av_frame_free(&result.first);
			} else {
				fprintf(ref, "audio %s %d %d frames %d samples %lld md5 %s\n", result.codec, result.sample_rate,
					result.channels, result.frames, (long long)result.samples, hex);
				fclose(pcm);
			}
			printf("%s: %s %s frames %d\n", name, clip.streams[slot].type == AVMEDIA_TYPE_VIDEO ? "video" : "audio",
				result.codec, result.frames);
		}
		fclose(ref);
		check_free(&clip);
	}
	fclose(list);
	return failures ? 1 : 0;
}
