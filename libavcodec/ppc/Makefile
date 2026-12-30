# subsystems
OBJS-$(CONFIG_AUDIODSP)                += ppc/audiodsp.o
OBJS-$(CONFIG_BLOCKDSP)                += ppc/blockdsp.o
OBJS-$(CONFIG_FDCTDSP)                 += ppc/fdctdsp.o
OBJS-$(CONFIG_H264CHROMA)              += ppc/h264chroma_init.o
OBJS-$(CONFIG_H264DSP)                 += ppc/h264dsp.o ppc/hpeldsp_altivec.o
OBJS-$(CONFIG_H264QPEL)                += ppc/h264qpel.o
OBJS-$(CONFIG_HPELDSP)                 += ppc/hpeldsp_altivec.o
OBJS-$(CONFIG_IDCTDSP)                 += ppc/idctdsp.o ppc/idctdsp_vmx128.o
OBJS-$(CONFIG_WMV2_DECODER)            += ppc/wmv2_mspel_vmx128.o
OBJS-$(CONFIG_LLVIDDSP)                += ppc/lossless_videodsp_altivec.o
OBJS-$(CONFIG_ME_CMP)                  += ppc/me_cmp.o
OBJS-$(CONFIG_MPEGAUDIODSP)            += ppc/mpegaudiodsp_altivec.o
OBJS-$(CONFIG_MPEGVIDEO)               += ppc/mpegvideo_altivec.o
OBJS-$(CONFIG_MPEGVIDEOENCDSP)         += ppc/mpegvideoencdsp.o
OBJS-$(CONFIG_PIXBLOCKDSP)             += ppc/pixblockdsp.o
OBJS-$(CONFIG_VC1DSP)                  += ppc/vc1dsp_altivec.o ppc/vc1dsp_vmx128.o
OBJS-$(CONFIG_VIDEODSP)                += ppc/videodsp.o
OBJS-$(CONFIG_VP3DSP)                  += ppc/vp3dsp_altivec.o
OBJS-$(CONFIG_VP8DSP)                  += ppc/vp8dsp_altivec.o ppc/vp8dsp_vmx128.o

# decoders/encoders
OBJS-$(CONFIG_HEVC_DECODER)            += ppc/hevcdsp.o
OBJS-$(CONFIG_MPEG4_DECODER)           += ppc/mpeg4videodsp.o
OBJS-$(CONFIG_SVQ1_ENCODER)            += ppc/svq1enc_altivec.o
OBJS-$(CONFIG_VORBIS_DECODER)          += ppc/vorbisdsp_altivec.o
OBJS-$(CONFIG_VP9_DECODER)             += ppc/vp9dsp_init.o ppc/vp9dsp_vmx128.o
OBJS-$(CONFIG_VP7_DECODER)             += ppc/vp8dsp_altivec.o

# HEVC's residual decoding has every bin read inline (hevc/cabac.c): with -O3's copies of its loops it takes 32 KB, all of
# Xenon's instruction cache, which two hardware threads share; with -O2 it takes 12.
ifeq ($(HAVE_VMX128),yes)
libavcodec/hevc/cabac.o: CFLAGS += -O2
endif
