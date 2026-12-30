// H.264 motion compensation beside a UI: called by a scratch copy of the ADK's host before each present, on the thread
// that submits the frames. env:MC_EVERY=N in app.txt predicts a 1080p frame every N presents; none, or 0, does nothing.
// Not part of the ADK. See README.md, "Decoding on the graphics chip".
#include <malloc.h>
#include <stdlib.h>

#include <xsdk/gpu.h>
#include <xsdk/kernel.h>
#include <xsdk/log.h>

#include "mc.h"
#include "scene.h"

enum {
	REPORT = 300,
	SLOTS = 4,
	SLOT_WORDS = 8,
	CHECKS = 3,
};

static McGpu gpu;
static volatile uint32_t *slots;

static double milliseconds(int slot)
{
	volatile const uint32_t *const words = slots + slot * SLOT_WORDS;
	return (xsdk_gpu_clock_value(words + 4) - xsdk_gpu_clock_value(words)) / 498750.0;
}

void mc_ui_frame(void)
{
	static int every = -1, presents, frames, checked;
	static double sum, most;
	if (every < 0) {
		const char *const text = getenv("MC_EVERY");
		every = text ? atoi(text) : 0;
		if (every) {
			uint8_t *const source = memalign(128, MC_BYTES);
			McBlock *const blocks = malloc(MC_WIDTH * MC_HEIGHT / 16 * sizeof(*blocks));
			slots = xsdk_gpu_alloc(SLOTS * SLOT_WORDS * 4);
			if (!source || !blocks || !slots || !mc_open(&gpu)) {
				xsdk_log_write("mc: no memory or shaders");
				every = 0;
			} else {
				uint32_t state = MC_SEED;
				mc_make_source(source, &state);
				mc_load(&gpu, 0, source);
				mc_clear(&gpu, 1);
				mc_prepare(&gpu, blocks, mc_make_blocks(blocks, 16, -1, 8, &state), 16);
			}
			free(blocks);
			free(source);
		}
		xsdk_log_write("mc: a frame every %d presents", every);
	}
	if (!every || ++presents % every)
		return;
	const int slot = frames % SLOTS;
	if (frames >= SLOTS) {  // four frames ago's, long done
		const double ms = milliseconds(slot);
		sum += ms;
		most = ms > most ? ms : most;
	}
	xsdk_gpu_set_target(1280, 720);
	xsdk_gpu_write_clock(xsdk_gpu_address(slots + slot * SLOT_WORDS), true);
	mc_draw(&gpu, 0, 1);
	xsdk_gpu_write_clock(xsdk_gpu_address(slots + slot * SLOT_WORDS + 4), true);
	(void)xsdk_gpu_fence();
	frames++;
	if (frames % REPORT == 0) {
		xsdk_log_write("mc: %d frames, GPU %.2f ms each, %.2f at most", frames, sum / REPORT, most);
		sum = most = 0;
		if (checked < CHECKS) {
			(void)xsdk_gpu_wait(xsdk_gpu_fence(), 1000);
			xsdk_log_write("mc: checksum %08X", (unsigned)mc_checksum((const volatile uint32_t *)gpu.frames[1]));
			mc_clear(&gpu, 1);
			checked++;
		}
	}
}
