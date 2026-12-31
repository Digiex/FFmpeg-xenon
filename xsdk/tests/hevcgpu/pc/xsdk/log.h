#pragma once
#include <stdio.h>
#define xsdk_log_write(...) (printf(__VA_ARGS__), putchar('\n'))
