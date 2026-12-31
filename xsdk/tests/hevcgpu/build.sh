#!/bin/bash
# Builds hevcgpu.xex, xsdk/gpu's HEVC passes against FFmpeg's own pictures: <work>/stage/default.xex, with the clips given
# (make_clips.sh makes some) in samples/. CLIP_PICTURES: how many pictures of each, 24 by default. gpu_check.sh finds most
# faults sooner, on the PC.
#
#   XSDK=<xsdk checkout, built> xsdk/tests/hevcgpu/build.sh <work> [clip]...
#
# Over build_ffmpeg.sh's build folder (FFMPEG_XSDK, default ~/build/ffmpeg-xsdk).
set -euo pipefail
xsdk=$(cd "${XSDK:?set XSDK to an xsdk checkout, built}" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
gpu=$(cd "$here/../../gpu" && pwd)
work=${1:?usage: build.sh <work> [clip]...}
shift
header=$gpu/hevc_shaders.h
if [ ! -f "$header" ] || [ -n "$(find "$gpu" -name '*.py' -newer "$header")" ]; then
	python3 "$gpu/gen_hevc_shaders.py" "$xsdk" > "$header.new" 2> "$gpu/hevc_shaders.log" || { tail -3 "$gpu/hevc_shaders.log"; exit 1; }
	mv "$header.new" "$header"
fi
cmake -S "$here" -B "$work/build" -DCMAKE_TOOLCHAIN_FILE="$xsdk/cmake/xsdk.cmake" -DCMAKE_BUILD_TYPE=Release \
	-DFFMPEG_XSDK="${FFMPEG_XSDK:-$HOME/build/ffmpeg-xsdk}" > /dev/null
cmake --build "$work/build" -j"$(nproc)"
mkdir -p "$work/stage/samples"
cp "$work/build/hevcgpu.xex" "$work/stage/default.xex"
: > "$work/stage/samples/list.txt"
for clip in "$@"; do
	cp "$clip" "$work/stage/samples/"
	echo "$(basename "$clip") ${CLIP_PICTURES:-24}" >> "$work/stage/samples/list.txt"
done
echo "hevcgpu: staged in $work/stage"
