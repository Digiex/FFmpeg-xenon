#!/bin/bash
# Builds this tree for the PC (x86-64 Linux, in WSL), the reference the console's decode is compared with: the same
# decoders, demuxers and parsers as build_ffmpeg.sh, C code only (no x86 assembly, as the console runs FFmpeg's C code
# wherever it has no AltiVec), plus the ffmpeg program and the framemd5 muxer to cross-check the reference writer.
#
#   xsdk/tests/build_host.sh [out, default ~/build/ffmpeg-host]
#
# HOST_CFLAGS adds compiler flags: -DCABAC_WINDOW=1 builds Xenon's CABAC engine (libavcodec/cabac_functions.h) for the PC.
set -euo pipefail

src=$(cd "$(dirname "$0")/../.." && pwd)
out=${1:-$HOME/build/ffmpeg-host}
. "$src/xsdk/components.sh"

mkdir -p "$out"
cd "$out"
# shellcheck disable=SC2046
"$src/configure" \
	--prefix="$out" \
	--enable-static --disable-shared --enable-pthreads \
	--disable-x86asm --disable-inline-asm \
	--extra-cflags="${HOST_CFLAGS:-}" \
	--disable-autodetect --enable-zlib --disable-doc --disable-debug \
	--disable-avdevice \
	--disable-everything \
	$(ffmpeg_components) \
	--enable-swscale --enable-swresample --enable-avfilter \
	--enable-ffmpeg --disable-ffprobe --disable-ffplay \
	--enable-muxer=framemd5 --enable-encoder=rawvideo --enable-encoder=pcm_s16le \
	--enable-filter=aresample --enable-filter=aformat --enable-filter=format --enable-filter=scale \
	--enable-filter=null --enable-filter=anull
make -j"$(nproc)"
make install-libs install-headers >/dev/null
echo "ffmpeg (host): $out/ffmpeg, $out/lib"
