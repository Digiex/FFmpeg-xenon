# What FFmpeg-xenon builds: the playback set. Sourced by build_ffmpeg.sh (the console) and tests/build_host.sh (the
# PC's reference build), so both decode with the same components.
#
# mp3 and mp2 are the fixed-point decoders, mp3float and mp2float the float ones (FFmpeg picks the float ones first);
# aac_fixed and ac3_fixed likewise. The checks use the fixed-point ones, whose output doesn't depend on float rounding.
#
# Windows Media: WMV 7/8/9 and VC-1 (wmv1, wmv2, wmv3, vc1) with the MS-MPEG-4 versions WMV builds on, and WMA 1/2,
# Pro and Lossless, in ASF (.wmv, .wma, .asf) and in xWMA. Also Flash video (flv: Sorenson H.263), Motion JPEG,
# Theora, ALAC (in MP4/M4A and CAF), DTS, the ADPCM in WAV and AVI, AIFF, and HLS playlists over http (with the
# crypto protocol, for AES-128 segments).
#
# Subtitles: the text ones (SubRip, ASS/SSA, MP4's mov_text, WebVTT, plain text) and the pictures (Blu-ray's PGS, DVD's,
# DVB's), in the containers above and in files of their own (.srt, .ass/.ssa, .vtt, .sup, .idx with .sub). Matroska
# files often have subtitle tracks compressed with zlib, which the demuxer undoes only in a build with zlib: both
# scripts enable it.
ffmpeg_decoders="h264 hevc mpeg4 h263 mpeg1video mpeg2video vp8 vp9
	wmv1 wmv2 wmv3 vc1 msmpeg4v1 msmpeg4v2 msmpeg4v3 flv mjpeg theora vp3
	aac aac_fixed mp3 mp3float mp2 mp2float ac3 ac3_fixed eac3 vorbis opus flac
	wmav1 wmav2 wmapro wmalossless alac dca adpcm_ms adpcm_ima_wav
	pcm_s16le pcm_s16be pcm_s24le pcm_s24be pcm_s32le pcm_u8 pcm_f32le pcm_alaw pcm_mulaw
	subrip srt ass ssa movtext webvtt text pgssub dvdsub dvbsub"
ffmpeg_demuxers="mov matroska avi mpegts mpegps mpegvideo mp3 ogg wav aac ac3 eac3 flac h264 hevc m4v
	asf xwma flv aiff caf dts hls srt ass webvtt sup vobsub"
ffmpeg_parsers="h264 hevc mpeg4video mpegvideo vp8 vp9 vc1 mjpeg vp3 aac aac_latm mpegaudio ac3 vorbis opus flac dca dvdsub dvbsub"
ffmpeg_protocols="file http tcp crypto"
# MPEG-4 Part 2 from Xvid and DivX often packs a B-frame into the packet of the P-frame before it ("packed
# bitstream"), which keeps frame threading to one frame at a time; this filter gives each frame its own packet.
ffmpeg_bsfs="mpeg4_unpack_bframes"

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
	ffmpeg_enable bsf $ffmpeg_bsfs
}
