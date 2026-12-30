#!/bin/bash
# Makes h264gpu's clips with the PC's ffmpeg, one with libx264: small pictures, each clip with something films seldom use.
#
#   PC_FFMPEG=ffmpeg.exe xsdk/tests/h264gpu/make_clips.sh <out>
set -euo pipefail
ffmpeg=${PC_FFMPEG:-ffmpeg.exe}
out=${1:?usage: make_clips.sh <out>}
mkdir -p "$out"
case $ffmpeg in *.exe) out=$(wslpath -m "$out" 2> /dev/null || cygpath -m "$out") ;; esac

clip() {
	local name=$1 from=$2 frames=$3
	shift 3
	"$ffmpeg" -hide_banner -loglevel error -y -f lavfi -i "$from" -frames:v "$frames" -pix_fmt yuv420p -c:v libx264 -threads 2 "$@" \
		"$out/$name.mp4"
}

zoom="mandelbrot=size=352x288:rate=30:start_scale=0.5,noise=alls=6:allf=t"
card="testsrc2=size=352x288:rate=30"
clip ip "$zoom" 24 -profile:v baseline -bf 0 -crf 26 -x264-params weightp=0:partitions=none:ref=1
clip i4 "$zoom" 24 -profile:v high -g 1 -crf 24
clip bframes "$zoom" 24 -profile:v high -bf 3 -crf 24 -x264-params ref=3:partitions=all:weightb=1:b-pyramid=normal
clip temporal "$zoom" 24 -profile:v high -bf 3 -crf 24 -x264-params ref=3:partitions=all:direct=temporal
clip parts "$card" 24 -profile:v high -bf 2 -crf 14 -x264-params ref=4:partitions=all:subme=9:me=umh:no-fast-pskip=1:direct=spatial
clip slices "$zoom" 24 -profile:v high -bf 2 -crf 22 -x264-params slices=4:constrained-intra=1:deblock=2,2
clip jvt "$zoom" 24 -profile:v high -bf 2 -crf 20 -x264-params cqm=jvt:chroma-qp-offset=4
clip cavlc "$zoom" 24 -profile:v main -bf 1 -crf 6 -x264-params cabac=0
clip fade "$card,fade=in:0:12,fade=out:12:12" 24 -profile:v high -bf 2 -crf 20 -x264-params weightp=2:ref=2
# Noise in stripes, for raw macroblocks beside others.
noise() { echo "if(mod(floor(X/$1)+floor(Y/$2)\,3)\,X/2+Y/4\,random($3)*255)"; }
clip pcm "nullsrc=size=352x288:rate=30,geq=lum='$(noise 48 32 1)':cb='$(noise 24 16 2)':cr='$(noise 24 16 3)'" 6 -profile:v high -qp 1 -bf 1 \
	-subq 7 -x264-params no-psy=1:aq-mode=0
clip odd "mandelbrot=size=328x200:rate=30" 24 -profile:v high -bf 2 -crf 24
clip move "$card,crop=w=176:h=144:x='88+88*sin(n*1.3)':y='72+72*cos(n*1.7)'" 24 -profile:v high -bf 2 -crf 18 -x264-params merange=64:ref=3
