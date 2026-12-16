#!/bin/bash
# Builds vc1check.xex over build_ffmpeg.sh's libraries: <work>/stage/default.xex. Its log says which of VC-1's DSP
# functions differ from C (none may) and how long each takes.
#
#   XSDK=<xsdk checkout, built> xsdk/tests/vc1check/build.sh [work, default ~/build/vc1check]
set -euo pipefail
xsdk=$(cd "${XSDK:?set XSDK to an xsdk checkout, built}" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$HOME/build/vc1check}
cmake -S "$here" -B "$work/build" -DCMAKE_TOOLCHAIN_FILE="$xsdk/cmake/xsdk.cmake" -DCMAKE_BUILD_TYPE=Release \
	-DFFMPEG_XSDK="${FFMPEG_XSDK:-$HOME/build/ffmpeg-xsdk}" > /dev/null
cmake --build "$work/build" -j"$(nproc)"
mkdir -p "$work/stage"
cp "$work/build/vc1check.xex" "$work/stage/default.xex"
echo "vc1check: staged in $work/stage"
