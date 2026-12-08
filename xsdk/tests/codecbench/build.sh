#!/bin/bash
# Builds codecbench.xex over build_ffmpeg.sh's libraries and stages it with the clips given: <work>/stage/default.xex,
# samples/ and samples/list.txt. With PROFILE="<clip> <seconds>", the bench first decodes that clip on one thread for
# that long, for xbdm_profile.py to sample (samples/profile.txt).
#
#   XSDK=<xsdk checkout, built> xsdk/tests/codecbench/build.sh <work> <clip>...
set -euo pipefail
xsdk=$(cd "${XSDK:?set XSDK to an xsdk checkout, built}" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
work=${1:?usage: build.sh <work> <clip>...}
shift
cmake -S "$here" -B "$work/build" -DCMAKE_TOOLCHAIN_FILE="$xsdk/cmake/xsdk.cmake" -DCMAKE_BUILD_TYPE=Release \
	-DFFMPEG_XSDK="${FFMPEG_XSDK:-$HOME/build/ffmpeg-xsdk}" > /dev/null
cmake --build "$work/build" -j"$(nproc)"
rm -rf "$work/stage"
mkdir -p "$work/stage/samples"
cp "$work/build/codecbench.xex" "$work/stage/default.xex"
for clip in "$@"; do
	cp "$clip" "$work/stage/samples/"
	basename "$clip" >> "$work/stage/samples/list.txt"
done
if [ -n "${PROFILE:-}" ]; then
	echo "$PROFILE" > "$work/stage/samples/profile.txt"
fi
echo "codecbench: staged in $work/stage"
