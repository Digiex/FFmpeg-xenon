#!/bin/bash
# Checks xsdk/gpu's hevc_queue.c on the PC, over gpu_check.sh's stand-in for the graphics chip, which has to have run in the same
# folder. Every frame against FFmpeg's own with several numbers of threads, then seeks, damage and an early end.
#
# REFUSED: the clips, by name without .mkv, that the queue has to refuse.
#
# DEFINES: for the compiler; -DHEVC_LIST_START=2 has every list begin too small and grow.
#
#   xsdk/tests/hevcgpu/play_check.sh <work> <clip>...     PICTURES=60 THREADS="2 5" JOBS=8 SANITIZE=1 (or thread, over a tsan work folder)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
source=$(cd "$here/../../.." && pwd)
work=${1:?usage: play_check.sh <work> <clip>...}
shift
cd "$work"
case ${SANITIZE:-} in "") sanitizer= ;; thread) sanitizer=-fsanitize=thread ;; *) sanitizer=-fsanitize=address,undefined ;; esac
gcc -O2 -g -msse4.1 -Wall -Wextra -Wno-unused-function -Wno-missing-field-initializers -fno-strict-aliasing $sanitizer -DPLAY_MAIN ${DEFINES:-} -I. -I"$here/pc" \
	-I"$source" -I"$source/xsdk/gpu" "$here/play.c" "$source/xsdk/gpu/hevc_queue.c" "$here/pc/gpu.c" pc/hevc_gpu.o -o play_check \
	libavformat/libavformat.a libavcodec/libavcodec.a libswresample/libswresample.a libavutil/libavutil.a -lm -lpthread
for clip in "$@"; do
	for threads in ${THREADS:-2 5}; do
		case " ${REFUSED:-} " in
			*" $(basename "$clip" .mkv) "*) printf '%s\0' refuse "$threads" "$clip" ;;
			*) printf '%s\0' verify "$threads" "$clip" abuse "$threads" "$clip" ;;
		esac
	done
done | xargs -0 -n 3 -P "${JOBS:-8}" bash -c 'out=$(ASAN_OPTIONS=detect_leaks=0 timeout "${LIMIT:-600}" ./play_check "$1" "'"${PICTURES:-60}"'" "$2" "$3" 2>&1); r=$?; echo "$out"; [ $r = 124 ] && echo "TIMEOUT: $*"; exit $r' _
