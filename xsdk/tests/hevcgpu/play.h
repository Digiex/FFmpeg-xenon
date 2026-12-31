#ifndef PLAY_H
#define PLAY_H
#include <stdbool.h>

// Clips decoded by hevc_queue, with so many of FFmpeg's threads; text says how it went.
extern int play_hold, play_frames;    // the frames held at once, and the most the queue may have
bool play(const char *path, int limit, int threads, bool verify, char *text, int text_bytes);
bool abuse(const char *path, int limit, int threads, char *text, int text_bytes);
#endif
