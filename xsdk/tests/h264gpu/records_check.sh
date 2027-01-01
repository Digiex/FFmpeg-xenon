#!/bin/bash
# Builds FFmpeg's H.264 decoder for the PC and checks that the recorder's records don't depend on the number of threads:
# every clip with one thread, then RUNS times with THREADS. Then lists_check.c, whether growing changes the lists. SANITIZE=1: with the thread sanitizer, which is slow.
#
#   xsdk/tests/h264gpu/records_check.sh <work> <clip>...     PICTURES=300 THREADS=4 RUNS=5
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
source=$(cd "$here/../../.." && pwd)
work=${1:?usage: records_check.sh <work> <clip>...}
shift
mkdir -p "$work"
cd "$work"
flags=
[ -n "${SANITIZE:-}" ] && flags=--toolchain=gcc-tsan
if [ ! -f config.h ]; then
	"$source/configure" $flags --disable-everything --disable-x86asm --disable-doc --disable-autodetect --disable-programs --enable-pthreads \
		--enable-decoder=h264 --enable-parser=h264 --enable-demuxer=mov,matroska --enable-protocol=file > configure.log
fi
make -j"$(nproc)" > make.log 2>&1 || { tail -20 make.log; exit 1; }
gcc -O2 -g ${SANITIZE:+-fsanitize=thread} -Wall -I. -I"$source" "$here/records_check.c" -o records_check libavformat/libavformat.a libavcodec/libavcodec.a \
	libswresample/libswresample.a libavutil/libavutil.a -lm -lpthread
gcc -O2 -g ${SANITIZE:+-fsanitize=thread} -Wall -Wno-unused-function -DJX_SMALL_START -I. -I"$source" "$here/lists_check.c" -o lists_check libavformat/libavformat.a \
	libavcodec/libavcodec.a libswresample/libswresample.a libavutil/libavutil.a -lm -lpthread
./records_check "${PICTURES:-300}" "${THREADS:-4}" "${RUNS:-5}" "$@"
./lists_check "${PICTURES:-300}" "$@"
