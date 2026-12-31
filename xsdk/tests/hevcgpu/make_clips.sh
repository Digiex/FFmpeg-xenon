#!/bin/bash
# Makes records_check.sh's clips with the PC's ffmpeg, one with libx265: small pictures, each clip with something films
# seldom use.
#
#   PC_FFMPEG=ffmpeg.exe xsdk/tests/hevcgpu/make_clips.sh <out>
set -euo pipefail
ffmpeg=${PC_FFMPEG:-ffmpeg.exe}
out=${1:?usage: make_clips.sh <out>}
mkdir -p "$out"
case $ffmpeg in *.exe) out=$(wslpath -m "$out" 2> /dev/null || cygpath -m "$out") ;; esac
moving="testsrc2=size=424x248:rate=24,noise=alls=12:allf=t"
fractal="mandelbrot=size=416x240:rate=24:start_scale=0.4:end_scale=0.05:end_pts=60"
clip() { # name, source, pixel format, x265's parameters
	"$ffmpeg" -nostdin -hide_banner -loglevel error -y -f lavfi -i "$2" -frames:v 40 -pix_fmt "$3" -c:v libx265 -preset medium -crf 24 \
		-x265-params "log-level=error:pools=2:frame-threads=1:keyint=20:$4" "$out/$1.mkv" &
}
clip plain "$moving" yuv420p bframes=3
clip ten "$fractal" yuv420p10le bframes=4:aq-mode=3
clip twelve "$fractal" yuv420p12le bframes=3
clip small_blocks "$moving" yuv420p10le ctu=16:min-cu-size=8:rect=1:amp=1:tu-intra-depth=3:tu-inter-depth=3
wait
clip fine "$fractal,noise=alls=20:allf=t" yuv420p10le crf=6:rect=1:amp=1:tu-intra-depth=4
clip constrained "$moving" yuv420p10le constrained-intra=1:bframes=2:intra-refresh=0
clip skips "$moving" yuv420p10le tskip=1:crf=16
clip weights "$fractal,fade=in:0:20:color=white,fade=out:20:20" yuv420p10le weightp=1:weightb=1:bframes=3
wait
clip scaling "$fractal" yuv420p10le scaling-list=default:crf=14
clip slices "$moving" yuv420p10le slices=3
clip unfiltered "$moving" yuv420p10le no-deblock=1:no-sao=1
clip offsets "$moving" yuv420p10le deblock=4,-3:cbqpoffs=6:crqpoffs=-5:no-strong-intra-smoothing=1:qg-size=8
wait
clip all_intra "$fractal" yuv420p10le keyint=1:tu-intra-depth=4
# Kinds the records don't take, to be refused:
clip refused_lossless "$moving" yuv420p10le cu-lossless=1:lossless=1
clip refused_444 "$moving" yuv444p10le crf=20
wait
