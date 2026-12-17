// FFmpeg's checkasm (tests/checkasm) as an xsdk title: every DSP function that has a version for this CPU against the C
// one, on random data, and with --bench how long both take. Its arguments are the words of checkasm.txt beside the
// .xex (checkasm's own: --bench, --test=vp9dsp, a seed...), without one "--bench". It writes to checkasm.log there.
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include <xsdk/log.h>

int ffmpeg_checkasm_main(int argc, const char *argv[]);

enum { MAX_ARGS = 16, STACK_BYTES = 4 * 1024 * 1024 };  // some tests keep half a megabyte on the stack

static int result;

static void *work(void *unused)
{
	(void)unused;
	static char words[MAX_ARGS][96];
	const char *argv[MAX_ARGS + 1] = { "checkasm" };
	int argc = 1;
	FILE *file = fopen("checkasm.txt", "r");
	if (file) {
		while (argc < MAX_ARGS && fscanf(file, "%95s", words[argc]) == 1) {
			argv[argc] = words[argc];
			argc++;
		}
		fclose(file);
	} else {
		argv[argc++] = "--bench";
	}
	// Both streams in the one file, a line at a time: what is there when a test brings the title down.
	freopen("checkasm.log", "w", stdout);
	setvbuf(stdout, NULL, _IOLBF, 1024);
	freopen("checkasm.err.log", "w", stderr);
	setvbuf(stderr, NULL, _IOLBF, 1024);
	result = ffmpeg_checkasm_main(argc, argv);
	fflush(stdout);
	fflush(stderr);
	return NULL;
}

int main(void)
{
	pthread_attr_t attributes;
	pthread_t thread;
	pthread_attr_init(&attributes);
	pthread_attr_setstacksize(&attributes, STACK_BYTES);
	if (pthread_create(&thread, &attributes, work, NULL) != 0) {
		xsdk_log_write("checkasm: no thread");
		return 1;
	}
	pthread_join(thread, NULL);
	// The report, where the console's other logs are.
	static const char *const names[] = { "checkasm.err.log", "checkasm.log" };
	for (int i = 0; i < 2; i++) {
		FILE *log = fopen(names[i], "r");
		char line[256];
		while (log && fgets(line, sizeof(line), log)) {
			line[strcspn(line, "\r\n")] = 0;
			xsdk_log_write("%s", line);
		}
		if (log)
			fclose(log);
	}
	xsdk_log_write("checkasm: returned %d", result);
	return result;
}
