#!/bin/bash
# Builds gpucost.xex: <work>/stage/default.xex.
#   XSDK=<xsdk checkout, built> xsdk/tests/gpucost/build.sh [work, default ~/build/gpucost]
set -euo pipefail
xsdk=$(cd "${XSDK:?set XSDK to an xsdk checkout, built}" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$HOME/build/gpucost}
mkdir -p "$work/stage"
python3 "$here/gen_cost.py" "$xsdk" > "$work/cost_shaders.h"
cmake -S "$here" -B "$work/build" -DCMAKE_TOOLCHAIN_FILE="$xsdk/cmake/xsdk.cmake" -DCMAKE_BUILD_TYPE=Release -DGENERATED="$work" > /dev/null
cmake --build "$work/build" -j"$(nproc)"
cp "$work/build/gpucost.xex" "$work/stage/default.xex"
