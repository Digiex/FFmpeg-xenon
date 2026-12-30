#!/bin/bash
# Builds h264gpu.xex, xsdk/gpu's H.264 stages against the standard's arithmetic: <work>/stage/default.xex.
#
#   XSDK=<xsdk checkout, built> xsdk/tests/h264gpu/build.sh [work, default ~/build/h264gpu]
#
# xsdk/gpu/h264_shaders.h comes from gen_shaders.py there, run by hand.
set -euo pipefail
xsdk=$(cd "${XSDK:?set XSDK to an xsdk checkout, built}" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$HOME/build/h264gpu}
cmake -S "$here" -B "$work/build" -DCMAKE_TOOLCHAIN_FILE="$xsdk/cmake/xsdk.cmake" -DCMAKE_BUILD_TYPE=Release > /dev/null
cmake --build "$work/build" -j"$(nproc)"
mkdir -p "$work/stage"
cp "$work/build/h264gpu.xex" "$work/stage/default.xex"
echo "h264gpu: staged in $work/stage"
