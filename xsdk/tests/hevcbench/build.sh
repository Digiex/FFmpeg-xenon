#!/bin/bash
# Builds hevcbench.xex and micro.xex (xsdk/HEVC.md) over build_ffmpeg.sh's libraries and stages the bench with the
# check's HEVC clips (make_samples.sh): <work>/stage/default.xex and samples/. Run the stage as ffcheck's (README.md).
#
#   XSDK=<xsdk checkout, built> xsdk/tests/hevcbench/build.sh [work, default ~/build/hevcbench]
set -euo pipefail
xsdk=$(cd "${XSDK:?set XSDK to an xsdk checkout, built}" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$HOME/build/hevcbench}
cmake -S "$here" -B "$work/build" -DCMAKE_TOOLCHAIN_FILE="$xsdk/cmake/xsdk.cmake" -DCMAKE_BUILD_TYPE=Release \
	-DFFMPEG_XSDK="${FFMPEG_XSDK:-$HOME/build/ffmpeg-xsdk}" > /dev/null
cmake --build "$work/build" -j"$(nproc)"
rm -rf "$work/stage"
mkdir -p "$work/stage/samples"
cp "$work/build/hevcbench.xex" "$work/stage/default.xex"
for clip in hevc_480.mkv hevc_720.mkv hevc_1080.mkv; do
	cp "${SAMPLES:-$HOME/build/ffcheck/samples}/$clip" "$work/stage/samples/"
	echo "$clip" >> "$work/stage/samples/list.txt"
done
echo "build_hevcbench: staged in $work/stage; micro.xex in $work/build"
