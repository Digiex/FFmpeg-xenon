#ifndef TEST_H
#define TEST_H
#include "../../gpu/h264_gpu.h"

extern int checks, failures;
void check(bool good, const char *what);
double now_ms(void);
double clock_ms(const H264Gpu *g, int from, int to);
// Whether there are clips. Without, the residual is tested alone.
bool streams(void);
#endif
