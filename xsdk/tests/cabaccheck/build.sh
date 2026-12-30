#!/bin/bash
# Builds and runs cabaccheck on the PC: Xenon's CABAC engine against FFmpeg's usual one, bin by bin (check.c).
#
#   xsdk/tests/cabaccheck/build.sh [ffmpeg-host build, default ~/build/ffmpeg-host] [runs]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$here/../../.." && pwd)
host=$(cd "${1:-$HOME/build/ffmpeg-host}" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
flags="-O2 -g -std=c17 -D_GNU_SOURCE -fsanitize=address,undefined -fno-sanitize=alignment -I$host -I$src"
for engine in 0 1; do
	name=$([ $engine = 1 ] && echo window_ || echo usual_)
	# shellcheck disable=SC2086
	gcc $flags -DCABAC_WINDOW=$engine -DENGINE=$name -Dff_init_cabac_decoder=${name}ff_init \
		-Dff_h264_cabac_tables=${name}tables -c "$here/engine.c" -o "$work/$name.o"
done
# shellcheck disable=SC2086
gcc $flags "$here/check.c" "$work"/*.o -o "$work/cabaccheck"
"$work/cabaccheck" "${2:-20000}"
