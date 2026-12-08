#!/bin/bash
# Builds the check and stages it: the PC's reference decode of every clip (ffcheck_host, against build_host.sh's
# libraries), and the console's title (ffcheck.xex, against build_ffmpeg.sh's). The stage folder is what goes to the
# console or to Xenia: ffcheck.xex, and samples\ with the clips, list.txt, and each clip's .ref and .pcm.
#
#   XSDK=<xsdk checkout, built> xsdk/tests/build_check.sh [work folder, default ~/build/ffcheck]
#
# It expects ~/build/ffmpeg-xsdk (build_ffmpeg.sh), ~/build/ffmpeg-host (build_host.sh) and <work>/samples
# (make_samples.sh); FFMPEG_XSDK and FFMPEG_HOST name other folders.
set -euo pipefail

xsdk=$(cd "${XSDK:?set XSDK to an xsdk checkout, built}" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$HOME/build/ffcheck}
target=${FFMPEG_XSDK:-$HOME/build/ffmpeg-xsdk}
host=${FFMPEG_HOST:-$HOME/build/ffmpeg-host}
samples=$work/samples
stage=$work/stage

if [ ! -f "$samples/list.txt" ]; then
	echo "build_check.sh: no $samples/list.txt; run make_samples.sh first" >&2
	exit 1
fi

# The PC's reference.
mkdir -p "$work/host"
cc -O2 -Wall -I"$host/include" -o "$work/host/ffcheck_host" "$here/ffcheck/host.c" "$here/ffcheck/check.c" \
	-L"$host/lib" -lavformat -lavcodec -lswscale -lswresample -lavutil -lm -lpthread
mkdir -p "$stage/samples"
cp "$samples"/* "$stage/samples/"
"$work/host/ffcheck_host" "$samples" "$stage/samples"

# The reference writer's frames, against the ffmpeg program's framemd5 of the same decode.
"$here/framemd5_check.sh" "$host/ffmpeg" "$stage/samples"

# The title.
cmake -S "$here/ffcheck" -B "$work/title" -DCMAKE_TOOLCHAIN_FILE="$xsdk/cmake/xsdk.cmake" -DFFMPEG_XSDK="$target" \
	-DCMAKE_BUILD_TYPE=Release > /dev/null
cmake --build "$work/title" -j"$(nproc)"
cp "$work/title/ffcheck.xex" "$stage/"
cp "$target/ffmpeg-xenon.commit" "$stage/"
echo "build_check.sh: staged in $stage"
