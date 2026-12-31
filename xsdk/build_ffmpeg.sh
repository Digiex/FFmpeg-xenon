#!/bin/bash
# Builds FFmpeg's libraries for the Xbox 360 from this tree, with xsdk's toolchain: libavutil, libavcodec,
# libavformat, libswscale and libswresample, static, as a title links them, with the playback set of decoders,
# demuxers and parsers (xsdk/README.md lists them).
#
#   XSDK=<xsdk checkout, built> xsdk/build_ffmpeg.sh [out, default ~/build/ffmpeg-xsdk]
#
# The out folder gets lib/*.a, include/ (FFmpeg's public headers), config.h and ffbuild/config.log from configure,
# ffmpeg-xenon.commit: the commit the libraries were built from, and COPYING.LGPLv2.1: their licence, which a title
# that links them ships (README.md, "Licence").
#
# lib/libh264gpu.a and lib/libhevcgpu.a are H.264 and HEVC decoded on the graphics chip (xsdk/gpu, README.md, HEVC.md), with
# their headers in include/xsdk/gpu; they're apart, as they need xsdk's GPU layer open.
#
# One external library, zlib (its own licence, permissive), which Matroska's compressed subtitle tracks need: built here
# from its source in ZLIB_SRC (default ~/build/zlib-1.3.1; https://zlib.net or GCC's source tree, which has a copy) into
# the out folder's lib/libz.a. A title links it with the rest. Without that folder the build goes on without it.
#
# LGPL only: no --enable-gpl, no --enable-nonfree and no other external libraries (autodetection is off).
# A title links these statically; xsdk/README.md has what that asks of it.
set -euo pipefail

xsdk=$(cd "${XSDK:?set XSDK to an xsdk checkout, built}" && pwd)
gcc=${XSDK_GCC:-$HOME/xsdk-gcc}/bin
src=$(cd "$(dirname "$0")/.." && pwd)
out=${1:-$HOME/build/ffmpeg-xsdk}

if [ ! -f "$xsdk/build/libxsdk.a" ]; then
	echo "build_ffmpeg.sh: $xsdk/build/libxsdk.a is missing; run make in $xsdk" >&2
	exit 1
fi

# --cpu=xenon (this branch's configure): -mcpu=cell without ldbrx and VSX, which Xenon lacks, and HAVE_VMX128, which
# keeps out FFmpeg's AltiVec code that uses the integer vector multiplies and sums VMX128 dropped (the gate below).
# AltiVec on, as every xsdk title has it (GCC won't mix -maltivec and -mno-altivec objects' vector ABIs), but no
# auto-vectorising, as GCC's vectoriser reaches for those same instructions. FFMPEG_ALTIVEC=0 builds without FFmpeg's AltiVec code (--disable-altivec), to compare;
# the default build can also turn it off at run time, with av_force_cpu_flags(0).
case ${FFMPEG_ALTIVEC:-1} in
	1) simd="--enable-altivec" ;;
	0) simd="--disable-altivec" ;;
	*) echo "FFMPEG_ALTIVEC is 1 or 0" >&2; exit 1 ;;
esac
cflags="-mcpu=cell -fno-pic -mstrict-align -fno-tree-vectorize -fno-tree-slp-vectorize -I$xsdk/include"
# configure links its checks as a title links: xsdk's start-up, linker script and library, then newlib.
ldflags="-static -nostdlib -T $xsdk/src/xsdk.ld"
libs="-Wl,--start-group $xsdk/build/libxsdk.a -lc -lm -lgcc -Wl,--end-group"

. "$src/xsdk/components.sh"

mkdir -p "$out"
out=$(cd "$out" && pwd)
zlib_src=${ZLIB_SRC:-$HOME/build/zlib-1.3.1}
zlib=""
if [ -f "$zlib_src/inflate.c" ]; then
	mkdir -p "$out/zlib" "$out/lib"
	for f in adler32 crc32 compress deflate inffast inflate inftrees trees uncompr zutil; do
		# shellcheck disable=SC2086
		"$gcc/powerpc-xsdk-elf-gcc" $cflags -O2 -ffunction-sections -fdata-sections -c "$zlib_src/$f.c" \
			-o "$out/zlib/$f.o"
	done
	cp "$zlib_src/zlib.h" "$zlib_src/zconf.h" "$out/zlib/"
	rm -f "$out/lib/libz.a"
	"$gcc/powerpc-xsdk-elf-ar" rcs "$out/lib/libz.a" "$out"/zlib/*.o
	zlib="--enable-zlib"
	cflags="$cflags -I$out/zlib"
	ldflags="$ldflags -L$out/lib"
else
	rm -f "$out/lib/libz.a"
	echo "build_ffmpeg.sh: no zlib source in $zlib_src: building without it; compressed Matroska tracks won't play" >&2
fi
cd "$out"
# shellcheck disable=SC2046
"$src/configure" \
	--prefix="$out" \
	--enable-cross-compile --target-os=none --arch=ppc --cpu=xenon \
	--cross-prefix="$gcc/powerpc-xsdk-elf-" \
	--extra-cflags="$cflags" --extra-ldflags="$ldflags" --extra-libs="$libs" \
	--enable-static --disable-shared --enable-pthreads \
	$simd \
	--disable-autodetect $zlib --disable-programs --disable-doc --disable-debug \
	--disable-avdevice --disable-avfilter \
	--disable-everything \
	$(ffmpeg_components) \
	--enable-swscale --enable-swresample \
	--enable-network \
	--enable-hardcoded-tables
make -j"$(nproc)"
make install-libs install-headers >/dev/null

# Their shaders, h264_shaders.h and hevc_shaders.h, aren't in the repository: made (python3, some seconds) when missing or
# older than their source.
gpu=$src/xsdk/gpu
mkdir -p "$out/include/xsdk/gpu"
for codec in h264 hevc; do
	header=$gpu/${codec}_shaders.h
	generator=$gpu/gen_shaders.py
	[ "$codec" = h264 ] || generator=$gpu/gen_hevc_shaders.py
	if [ ! -f "$header" ] || [ -n "$(find "$gpu" -name '*.py' -newer "$header")" ]; then
		python3 "$generator" "$xsdk" > "$header.new" 2> "$gpu/${codec}_shaders.log" || { tail -5 "$gpu/${codec}_shaders.log" >&2; exit 1; }
		mv "$header.new" "$header"
	fi
	mkdir -p "$out/${codec}gpu"
	for f in ${codec}_gpu ${codec}_queue; do
		# shellcheck disable=SC2086
		"$gcc/powerpc-xsdk-elf-gcc" $cflags -O2 -std=gnu17 -ffunction-sections -fdata-sections -I"$src" -I"$out" \
			-c "$gpu/$f.c" -o "$out/${codec}gpu/$f.o"
	done
	rm -f "$out/lib/lib${codec}gpu.a"
	"$gcc/powerpc-xsdk-elf-ar" rcs "$out/lib/lib${codec}gpu.a" "$out/${codec}gpu/${codec}_gpu.o" "$out/${codec}gpu/${codec}_queue.o"
	cp "$gpu/${codec}_"{queue,gpu,lists,records}.h "$out/include/xsdk/gpu/"
	cp "$src/libavcodec/${codec}_recorder.h" "$out/include/libavcodec/"
done

# The gate: an instruction VMX128 dropped would be an illegal instruction on the console. GCC emits them for any
# multiply of integer vectors, and FFmpeg's AltiVec code asks for them by name (vec_mladd, vec_msum, vec_mule,
# vec_mradds).
dropped=$("$gcc/powerpc-xsdk-elf-objdump" -d --no-show-raw-insn lib/*.a |
	awk -F'\t' '/^[0-9a-f]+ <.*>:$/ {f=$0} NF>=2 {split($2,a," "); if (a[1] ~ /^(vmule|vmulo|vmladduhm|vmsum|vmhadd|vmhradd|vsum)/) print a[1], f}')
if [ -n "$dropped" ]; then
	echo "build_ffmpeg.sh: instructions Xenon's VMX128 doesn't have:" >&2
	sort <<< "$dropped" | uniq -c | sort -rn | head -60 >&2
	exit 1
fi
# The commit the libraries were built from. A tree with changes not committed says so.
{ git -C "$src" rev-parse HEAD; git -C "$src" diff --quiet HEAD -- . || echo changed; } > "$out/ffmpeg-xenon.commit"
cp "$src/COPYING.LGPLv2.1" "$out/"
echo "ffmpeg (xsdk): $(ls "$out"/lib/*.a | tr '\n' ' ')"
