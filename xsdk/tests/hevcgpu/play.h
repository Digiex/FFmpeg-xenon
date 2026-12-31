#ifndef PLAY_H
#define PLAY_H
#include <stdbool.h>

// Clips decoded by hevc_queue, with so many of FFmpeg's threads; text says how it went.
extern int play_hold, play_frames, play_pause;  // the frames held at once, the most the queue may have, and seconds stood still at the tenth
bool play(const char *path, int limit, int threads, bool verify, char *text, int text_bytes);
bool abuse(const char *path, int limit, int threads, char *text, int text_bytes);
#endif
