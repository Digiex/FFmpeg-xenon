#pragma once
#include <stdint.h>
typedef struct PcGpu PcGpu;
typedef void (*PcShader)(PcGpu *gpu, float index);
typedef struct { PcShader microcode; } XsdkShader;
