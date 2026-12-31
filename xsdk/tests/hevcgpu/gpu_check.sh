#!/bin/bash
# Checks xsdk/gpu's HEVC passes on the PC: hevc_gpu.c as it is, over a stand-in for the graphics chip (pc/), with the shaders
# written as C by compute.py. After records_check.sh, in the same folder. What this can't show: xsdk's assembler, the console's
# timing and its caches.
#
#   xsdk/tests/hevcgpu/gpu_check.sh <work> <clip>...     PICTURES=60 JOBS=8 SANITIZE=1
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
source=$(cd "$here/../../.." && pwd)
work=${1:?usage: gpu_check.sh <work> <clip>...}
shift
cd "$work"
mkdir -p pc
if [ ! -f pc/hevc_shaders.h ] || [ -n "$(find "$source/xsdk/gpu" -name '*.py' -newer pc/hevc_shaders.h)" ]; then
	python3 "$source/xsdk/gpu/gen_hevc_shaders.py" pc > pc/new.h 2> pc/shaders.log || { tail -1 pc/shaders.log; exit 1; }
	mv pc/new.h pc/hevc_shaders.h
	rm -f pc/hevc_gpu.o
fi
flags="-O2 -g -msse4.1 -Wall -Wextra -Wno-unused-function -Wno-missing-field-initializers -fno-strict-aliasing ${SANITIZE:+-fsanitize=address,undefined}"
# hevc_gpu.c looks for hevc_shaders.h beside it first, where the console's may lie.
cp "$source/xsdk/gpu/hevc_gpu.c" pc/hevc_gpu.c
# -O1: the shaders are 60 000 lines.
gcc $flags -O1 -Wno-unused-variable -Ipc -I"$here/pc" -I"$source/xsdk/gpu" -c pc/hevc_gpu.c -o pc/hevc_gpu.o
gcc $flags -I. -I"$here/pc" -I"$source" "$here/gpu_check.c" "$here/rebuild.c" "$here/pc/gpu.c" pc/hevc_gpu.o -o gpu_check libavformat/libavformat.a \
	libavcodec/libavcodec.a libswresample/libswresample.a libavutil/libavutil.a -lm -lpthread
gcc $flags -DEXTREMES_MAIN -Wno-sign-compare -I. -I"$here/pc" -I"$source" "$here/extremes.c" "$here/rebuild.c" "$here/pc/gpu.c" pc/hevc_gpu.o -o extremes
ASAN_OPTIONS=detect_leaks=0 ./extremes "${ROUNDS:-60}"
printf '%s\0' "$@" | xargs -0 -P "${JOBS:-8}" -I{} bash -c 'out=$(ASAN_OPTIONS=detect_leaks=0 timeout "${LIMIT:-600}" ./gpu_check "$1" "$2" 2>&1); r=$?; echo "$out"; exit $r' _ "${PICTURES:-60}" {}
