#!/bin/bash
# Builds idctcheck.xex over build_ffmpeg.sh's libraries: <work>/stage/default.xex. Its log says which of the inverse
# DCTs differ from C (none may) and how long each takes.
#
#   XSDK=<xsdk checkout, built> xsdk/tests/idctcheck/build.sh [work, default ~/build/idctcheck]
set -euo pipefail
xsdk=$(cd "${XSDK:?set XSDK to an xsdk checkout, built}" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
work=${1:-$HOME/build/idctcheck}
cmake -S "$here" -B "$work/build" -DCMAKE_TOOLCHAIN_FILE="$xsdk/cmake/xsdk.cmake" -DCMAKE_BUILD_TYPE=Release \
	-DFFMPEG_XSDK="${FFMPEG_XSDK:-$HOME/build/ffmpeg-xsdk}" > /dev/null
cmake --build "$work/build" -j"$(nproc)"
mkdir -p "$work/stage"
cp "$work/build/idctcheck.xex" "$work/stage/default.xex"
echo "idctcheck: staged in $work/stage"
