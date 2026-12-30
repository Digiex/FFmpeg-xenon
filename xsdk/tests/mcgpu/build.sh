#!/bin/bash
# Builds mcgpu.xex, H.264 motion compensation by vertex shaders against FFmpeg's: <work>/stage/default.xex. FFmpeg's
# libraries come from build_ffmpeg.sh (-DFFMPEG_XSDK=<its out folder>).
#
#   XSDK=<xsdk checkout, built> xsdk/tests/mcgpu/build.sh [work, default ~/build/mcgpu]
#
# shaders.h comes from gen_shaders.py, run by hand. ui_host.sh puts the same code beside an app's interface.
set -euo pipefail
xsdk=$(cd "${XSDK:?set XSDK to an xsdk checkout, built}" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$HOME/build/mcgpu}
cmake "${@:2}" -S "$here" -B "$work/build" -DCMAKE_TOOLCHAIN_FILE="$xsdk/cmake/xsdk.cmake" -DCMAKE_BUILD_TYPE=Release > /dev/null
cmake --build "$work/build" -j"$(nproc)"
mkdir -p "$work/stage"
cp "$work/build/mcgpu.xex" "$work/stage/default.xex"
echo "mcgpu: staged in $work/stage"
