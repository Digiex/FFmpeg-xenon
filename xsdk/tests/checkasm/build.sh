#!/bin/bash
# Builds checkasm.xex, FFmpeg's checkasm as a title, over build_ffmpeg.sh's out folder: <work>/stage/default.xex, with
# the arguments given in checkasm.txt (none: --bench of everything).
#
#   XSDK=<xsdk checkout, built> xsdk/tests/checkasm/build.sh <work> [checkasm's arguments...]
set -euo pipefail
xsdk=$(cd "${XSDK:?set XSDK to an xsdk checkout, built}" && pwd)
here=$(cd "$(dirname "$0")" && pwd)
gcc=${XSDK_GCC:-$HOME/xsdk-gcc}/bin
ffmpeg=${FFMPEG_XSDK:-$HOME/build/ffmpeg-xsdk}
work=${1:?usage: build.sh <work> [checkasm arguments...]}
shift
make -s -C "$ffmpeg" -j"$(nproc)" tests/checkasm/checkasm 2> /dev/null
# The title has the main function: checkasm's gets another name.
"$gcc/powerpc-xsdk-elf-objcopy" --redefine-sym main=ffmpeg_checkasm_main "$ffmpeg/tests/checkasm/checkasm.o" \
	"$ffmpeg/tests/checkasm/main.o"
cmake -S "$here" -B "$work/build" -DCMAKE_TOOLCHAIN_FILE="$xsdk/cmake/xsdk.cmake" -DCMAKE_BUILD_TYPE=Release \
	-DFFMPEG_XSDK="$ffmpeg" > /dev/null
cmake --build "$work/build" -j"$(nproc)"
mkdir -p "$work/stage"
cp "$work/build/checkasm.xex" "$work/stage/default.xex"
echo "${@:---bench}" > "$work/stage/checkasm.txt"
echo "checkasm: staged in $work/stage"
