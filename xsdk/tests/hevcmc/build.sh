#!/bin/bash
# Builds hevcmc.xex: <work>/stage/default.xex, with the vectors given and samples/list.txt. A vector file is two
# little-endian int32 (the picture's size in 8x8 blocks), then for each block six int16: lists used (1, 2 or
# 3), a reference's distance in each byte, and two vectors in quarter samples.
#   XSDK=<xsdk checkout, built> xsdk/tests/hevcmc/build.sh <work> <vectors>...
set -euo pipefail
xsdk=$(cd "${XSDK:?set XSDK to an xsdk checkout, built}" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
work=${1:?usage: build.sh <work> <vectors>...}
shift
mkdir -p "$work/stage/samples"
python3 "$here/gen_shaders_hevc.py" "$xsdk" "$here/../../gpu" > "$work/shaders.h"
cmake -S "$here" -B "$work/build" -DCMAKE_TOOLCHAIN_FILE="$xsdk/cmake/xsdk.cmake" -DCMAKE_BUILD_TYPE=Release -DGENERATED="$work" > /dev/null
cmake --build "$work/build" -j"$(nproc)"
cp "$work/build/hevcmc.xex" "$work/stage/default.xex"
: > "$work/stage/samples/list.txt"
for file in "$@"; do
	cp "$file" "$work/stage/samples/"
	basename "$file" >> "$work/stage/samples/list.txt"
done
