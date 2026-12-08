#!/bin/bash
# Makes the check's clips with the PC's ffmpeg, one with the encoders FFmpeg-xenon only decodes (libx264, libx265,
# libvpx, libmp3lame, libvorbis, libopus: a "full" Windows build such as gyan.dev's has them). From WSL it runs
# ffmpeg.exe through Windows interop.
#
#   PC_FFMPEG=ffmpeg.exe xsdk/tests/make_samples.sh [out, default ~/build/ffcheck/samples]
#
# Video: a Mandelbrot zoom (detail everywhere, and motion) at 30 fps, 2 s, in each codec at 480p, 720p and 1080p, at
# bit rates near what files of that size have, so the decoders do realistic work. The 480p ones carry audio too.
# Audio: 10 s of two tones and noise, stereo, 48 kHz, in each audio codec. list.txt names them all.
set -euo pipefail

ffmpeg=${PC_FFMPEG:-ffmpeg.exe}
out=${1:-$HOME/build/ffcheck/samples}
mkdir -p "$out"
out=$(cd "$out" && pwd)

# A path the ffmpeg in use can open: a Windows one for ffmpeg.exe.
pc_path() {
	case $ffmpeg in
		*.exe) wslpath -w "$1" ;;
		*) echo "$1" ;;
	esac
}

encode() {
	local name=$1
	shift
	echo "make_samples.sh: $name" >&2
	"$ffmpeg" -hide_banner -loglevel error -y "$@" "$(pc_path "$out/$name")"
	echo "$name" >> "$out/list.txt.new"
}

rm -f "$out/list.txt.new"
seconds=2
audio_seconds=10
tones="aevalsrc=exprs=0.3*sin(2*PI*440*t)+0.1*sin(2*PI*1320*t)+0.05*(random(0)-0.5)|0.3*sin(2*PI*554*t)+0.1*sin(2*PI*2216*t)+0.05*(random(1)-0.5):s=48000"

for size in 480 720 1080; do
	case $size in
		480) dims=854x480; rate=1500k ;;
		720) dims=1280x720; rate=3000k ;;
		1080) dims=1920x1080; rate=6000k ;;
	esac
	video=(-f lavfi -i "mandelbrot=size=$dims:rate=30" -t $seconds -pix_fmt yuv420p -b:v $rate -maxrate $rate -bufsize $rate)
	audio=()
	if [ $size = 480 ]; then
		audio=(-f lavfi -t $seconds -i "$tones" -ac 2)
	fi
	a() { [ $size = 480 ] && echo "$@" || echo -an; }
	# H.264 High, CABAC and B-frames, in MP4.
	encode h264_$size.mp4 "${video[@]:0:4}" "${audio[@]}" "${video[@]:4}" -c:v libx264 -preset medium -profile:v high \
		$(a -c:a aac -b:a 128k)
	# HEVC Main, in Matroska.
	encode hevc_$size.mkv "${video[@]:0:4}" "${audio[@]}" "${video[@]:4}" -c:v libx265 -preset fast -x265-params log-level=error \
		$(a -c:a ac3 -b:a 192k)
	# MPEG-4 Part 2 (ASP, B-frames), in AVI.
	encode mpeg4_$size.avi "${video[@]:0:4}" "${audio[@]}" "${video[@]:4}" -c:v mpeg4 -vtag xvid -bf 2 -mbd rd \
		$(a -c:a libmp3lame -b:a 128k)
	# MPEG-2 Main, in MPEG-PS at 480p (with MP2) and MPEG-TS above.
	if [ $size = 480 ]; then
		encode mpeg2_$size.mpg "${video[@]:0:4}" "${audio[@]}" "${video[@]:4}" -c:v mpeg2video -bf 2 -c:a mp2 -b:a 192k
	else
		encode mpeg2_$size.ts "${video[@]}" -c:v mpeg2video -bf 2
	fi
	# VP8 with Vorbis and VP9 (profile 0) with Opus, in WebM.
	encode vp8_$size.webm "${video[@]:0:4}" "${audio[@]}" "${video[@]:4}" -c:v libvpx -deadline good -cpu-used 4 \
		$(a -c:a libvorbis -q:a 4)
	encode vp9_$size.webm "${video[@]:0:4}" "${audio[@]}" "${video[@]:4}" -c:v libvpx-vp9 -deadline good -cpu-used 4 \
		-row-mt 1 $(a -c:a libopus -b:a 128k)
	# WMV 8 with WMA 2, in ASF. FFmpeg has no WMV 9 or VC-1 encoder, so those decoders have no clip of their own.
	encode wmv2_$size.wmv "${video[@]:0:4}" "${audio[@]}" "${video[@]:4}" -c:v wmv2 $(a -c:a wmav2 -b:a 128k)
	if [ $size = 480 ]; then
		# The older formats, at 480p only: MS-MPEG-4 v3 (DivX 3) with MS ADPCM in AVI, Sorenson H.263 with AAC in FLV,
		# Motion JPEG with PCM in AVI, Theora with Vorbis in Ogg.
		encode msmpeg4_$size.avi "${video[@]:0:4}" "${audio[@]}" "${video[@]:4}" -c:v msmpeg4 -c:a adpcm_ms
		encode flv_$size.flv "${video[@]:0:4}" "${audio[@]}" "${video[@]:4}" -c:v flv -c:a aac -b:a 128k
		encode mjpeg_$size.avi "${video[@]:0:4}" "${audio[@]}" "${video[@]:4:2}" -pix_fmt yuvj420p -c:v mjpeg -q:v 4 -c:a pcm_s16le
		encode theora_$size.ogv "${video[@]:0:4}" "${audio[@]}" "${video[@]:4}" -c:v libtheora -c:a libvorbis -q:a 4
	fi
done

tone=(-f lavfi -t $audio_seconds -i "$tones" -ac 2)
encode aac.m4a "${tone[@]}" -c:a aac -b:a 128k
encode mp3.mp3 "${tone[@]}" -c:a libmp3lame -b:a 192k
encode ac3.mpg "${tone[@]}" -c:a ac3 -b:a 192k -f vob
encode eac3.mkv "${tone[@]}" -c:a eac3 -b:a 192k
encode vorbis.ogg "${tone[@]}" -c:a libvorbis -q:a 4
encode opus.opus "${tone[@]}" -c:a libopus -b:a 128k
encode flac.flac "${tone[@]}" -c:a flac
encode pcm.wav "${tone[@]}" -c:a pcm_s16le
encode wma.wma "${tone[@]}" -c:a wmav2 -b:a 128k
encode alac.m4a "${tone[@]}" -c:a alac
encode dts.dts "${tone[@]}" -c:a dca -strict -2 -b:a 768k
encode aiff.aiff "${tone[@]}" -c:a pcm_s16be
encode adpcm_ima.wav "${tone[@]}" -c:a adpcm_ima_wav
mv "$out/list.txt.new" "$out/list.txt"
echo "make_samples.sh: $(wc -l < "$out/list.txt") clips in $out"
