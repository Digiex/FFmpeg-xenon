#!/bin/bash
# Builds FFmpeg's HEVC decoder for the PC and checks its records: pictures made from them alone (rebuild.c) against its
# own, and that they don't depend on the number of threads. SANITIZE=tsan or asan: with that sanitizer, which is slow (tsan may need setarch -R before it); DAMAGE=1: with
# broken packets, when only crashes and pictures without an end are faults.
#
#   xsdk/tests/hevcgpu/records_check.sh <work> <clip>...     PICTURES=60 THREADS=6 RUNS=3 JOBS=4
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
source=$(cd "$here/../../.." && pwd)
work=${1:?usage: records_check.sh <work> <clip>...}
shift
mkdir -p "$work"
cd "$work"
flags=
[ -n "${SANITIZE:-}" ] && flags=--toolchain=gcc-$SANITIZE
if [ ! -f config.h ]; then
	"$source/configure" $flags --disable-everything --disable-x86asm --disable-doc --disable-autodetect --disable-programs --enable-pthreads \
		--enable-decoder=hevc --enable-parser=hevc --enable-demuxer=mov,matroska,hevc --enable-protocol=file > configure.log
fi
make -j"$(nproc)" > make.log 2>&1 || { grep -m9 -B1 -A3 "error" make.log; exit 1; }
grep -A4 "recorder.*warning\|hevc/.*warning" make.log || true
case ${SANITIZE:-} in tsan) sanitizer=-fsanitize=thread ;; asan) sanitizer=-fsanitize=address ;; *) sanitizer= ;; esac
gcc -O3 -g $sanitizer -Wall -Wextra -I. -I"$source" "$here/records_check.c" "$here/rebuild.c" -o records_check libavformat/libavformat.a \
	libavcodec/libavcodec.a libswresample/libswresample.a libavutil/libavutil.a -lm -lpthread
# The clips side by side, each one's report whole.
printf '%s\0' "$@" | xargs -0 -P "${JOBS:-4}" -I{} bash -c 'out=$(timeout "${LIMIT:-600}" ./records_check "$1" "$2" "$3" "$4" 2>&1); r=$?; echo "$out"; exit $r' _ \
	"${PICTURES:-60}" "${THREADS:-6}" "${RUNS:-3}" {}
