#ifndef TEST_H
#define TEST_H
#include "../../gpu/h264_gpu.h"

extern int checks, failures;
void check(bool good, const char *what);
double now_ms(void);
double clock_ms(const H264Work *g, int from, int to);
uint32_t free_kb(void);
// Another thread draws while play decodes, between the decoder's commands.
extern bool sharing;
// A clip decoded by h264_queue, with so many of FFmpeg's threads.
void play(const char *name, int limit, int threads, bool verify);
// Whether there are clips. Without, the residual is tested alone.
bool streams(void);
#endif
