#!/bin/bash
# Builds memexport.xex, which finds out whether vertex shaders write to memory and how fast: <work>/stage/default.xex.
#
#   XSDK=<xsdk checkout, built> xsdk/tests/memexport/build.sh [work, default ~/build/memexport [-DHANG=ON]]
#
# shaders.h comes from gen_shaders.py, run by hand.
set -euo pipefail
xsdk=$(cd "${XSDK:?set XSDK to an xsdk checkout, built}" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$HOME/build/memexport}
cmake "${@:2}" -S "$here" -B "$work/build" -DCMAKE_TOOLCHAIN_FILE="$xsdk/cmake/xsdk.cmake" -DCMAKE_BUILD_TYPE=Release > /dev/null
cmake --build "$work/build" -j"$(nproc)"
mkdir -p "$work/stage"
cp "$work/build/memexport.xex" "$work/stage/default.xex"
echo "memexport: staged in $work/stage"
