# What FFmpeg-xenon builds: the playback set. Sourced by build_ffmpeg.sh (the console) and tests/build_host.sh (the
# PC's reference build), so both decode with the same components.
#
# mp3 and mp2 are the fixed-point decoders, mp3float and mp2float the float ones (FFmpeg picks the float ones first);
# aac_fixed and ac3_fixed likewise. The checks use the fixed-point ones, whose output doesn't depend on float rounding.
ffmpeg_decoders="h264 hevc mpeg4 h263 mpeg1video mpeg2video vp8 vp9
	aac aac_fixed mp3 mp3float mp2 mp2float ac3 ac3_fixed eac3 vorbis opus flac
	pcm_s16le pcm_s16be pcm_s24le pcm_s24be pcm_s32le pcm_u8 pcm_f32le pcm_alaw pcm_mulaw"
ffmpeg_demuxers="mov matroska avi mpegts mpegps mpegvideo mp3 ogg wav aac ac3 eac3 flac h264 hevc m4v"
ffmpeg_parsers="h264 hevc mpeg4video mpegvideo vp8 vp9 aac aac_latm mpegaudio ac3 vorbis opus flac"
ffmpeg_protocols="file http tcp"

# --enable-<kind>=<name> for each name.
ffmpeg_enable() {
	local kind=$1
	shift
	for name in $*; do
		printf -- "--enable-%s=%s " "$kind" "$name"
	done
}

ffmpeg_components() {
	ffmpeg_enable decoder $ffmpeg_decoders
	ffmpeg_enable demuxer $ffmpeg_demuxers
	ffmpeg_enable parser $ffmpeg_parsers
	ffmpeg_enable protocol $ffmpeg_protocols
}
