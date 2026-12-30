#!/bin/bash
# Builds h264gpu.xex, xsdk/gpu's H.264 stages against the standard's arithmetic and against FFmpeg's own pictures:
# <work>/stage/default.xex, with the clips given (make_clips.sh makes some) in samples/. CLIP_PICTURES: how many
# pictures of each, 24 by default. Without clips it tests the residual alone.
#
#   XSDK=<xsdk checkout, built> xsdk/tests/h264gpu/build.sh [work, default ~/build/h264gpu] [clip]...
#
# Over build_ffmpeg.sh's build folder (FFMPEG_XSDK, default ~/build/ffmpeg-xsdk). Makes xsdk/gpu/h264_shaders.h anew when
# a shader's source is newer.
set -euo pipefail
xsdk=$(cd "${XSDK:?set XSDK to an xsdk checkout, built}" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
gpu=$(cd "$here/../../gpu" && pwd)
work=${1:-$HOME/build/h264gpu}
shift || true
header=$gpu/h264_shaders.h
if [ ! -f "$header" ] || [ -n "$(find "$gpu" -name '*.py' -newer "$header")" ]; then
	python3 "$gpu/gen_shaders.py" "$xsdk" > "$header.new" 2> "$gpu/h264_shaders.log"
	mv "$header.new" "$header"
fi
cmake -S "$here" -B "$work/build" -DCMAKE_TOOLCHAIN_FILE="$xsdk/cmake/xsdk.cmake" -DCMAKE_BUILD_TYPE=Release \
	-DFFMPEG_XSDK="${FFMPEG_XSDK:-$HOME/build/ffmpeg-xsdk}" > /dev/null
cmake --build "$work/build" -j"$(nproc)"
mkdir -p "$work/stage/samples"
cp "$work/build/h264gpu.xex" "$work/stage/default.xex"
rm -f "$work/stage/samples/list.txt"
for clip in "$@"; do
	cp "$clip" "$work/stage/samples/"
	echo "$(basename "$clip") ${CLIP_PICTURES:-24}" >> "$work/stage/samples/list.txt"
done
echo "h264gpu: staged in $work/stage"
