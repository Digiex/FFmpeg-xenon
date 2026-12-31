#pragma once
#include <pthread.h>
#include <unistd.h>
static inline int xsdk_thread_sleep(unsigned ms) { return usleep(ms * 1000); }
static inline pthread_t xsdk_pthread_handle(pthread_t thread) { return thread; }
static inline int xsdk_thread_place(pthread_t thread, int hardware) { (void)thread; (void)hardware; return 0; }
